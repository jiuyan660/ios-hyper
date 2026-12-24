/*
 * SoCCP (System On Chip Control Processor) GLINK & PMIC battery manager probe for SM8850 (popsicle).
 * Opt-in via boot-arg:
 *   soccp=1 : probe SMEM partition (0, 19), attach to GLINK (PMIC_RTR_SOCCP_APPS), poll battmgr
 *   soccp=2 : same as soccp=1, plus dump all battery / USB / WLS property indices once to the log
 *
 * Hardware parameters from popsicle's Android device tree:
 *   - smem_region: 0x81d00000 (2 MiB), remote-pid: 19 (0x13)
 *   - qcom,ipcc@1106000: client 13 (0xd), signal 0 = GLINK, signal 2 = SMP2P
 *   - qcom,smp2p-soccp: qcom,smem = <617 616> (theirs 0x269, ours 0x268)
 *   - glink-edge: items 478/479/480, channel "PMIC_RTR_SOCCP_APPS"
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "board.h"
#include "glink_queue.h"
#include "log.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern kern_return_t thread_terminate(thread_t thread);

#define SMEM_PHYS               0x81d00000UL
#define SMEM_SIZE               0x00200000u
#define SMEM_US                 0
#define SMEM_SOCCP              19
#define SMEM_GLOBAL             0xfffe
#define SMEM_CANARY             0xa5a5

#define IPCC_PHYS               0x01106000UL
#define IPCC_SIZE               0x1000UL
#define IPCC_SEND               0x0c
#define IPCC_SOCCP              13u
#define IPCC_GLINK              0u

#define ITEM_SMP2P_OURS         616
#define ITEM_SMP2P_THEIRS       617
#define ITEM_GLINK_DESCRIPTOR   478
#define ITEM_GLINK_OUR_QUEUE    479
#define ITEM_GLINK_THEIR_QUEUE  480

#define BATTMGR_OWNER           32778
#define PMIC_GLINK_OWNER_USBC   32779   /* 0x800b: UCSI / USBC on SoCCP */
#define BATTMGR_REQUEST         1
#define BATTMGR_NOTICE          2
#define BATTMGR_GET_PRESENT_OP  0x00    /* 16B req -> 16B resp */
#define BATTMGR_GET_STATUS_OP   0x01    /* 16B req -> 40B resp (SOC/I/V/T) */
#define BATTMGR_GET_INFO_OP     0x09    /* 16B req -> 736B resp (full_cap at +20) */
#define BATTMGR_BATTERY_GET     0x30
#define BATTMGR_USB_GET         0x32
#define BATTMGR_USB_SET         0x33
#define BATTMGR_WLS_GET         0x34
#define BATTMGR_INIT_OP         0x47    /* 12B req */

#define USBC_UCSI_READ_OP       0x11    /* 64B req -> 64B resp */
#define USBC_UCSI_WRITE_OP      0x12    /* 64B req -> 16B resp */
#define USBC_STATUS_READ_OP     0x14    /* 48B req -> 48B resp */
#define USBC_STATUS_WRITE_OP    0x15    /* 20B req -> 16B resp */

#define BATT_STATUS             0
#define BATT_HEALTH             1
#define BATT_PRESENT            2
#define BATT_CAPACITY           4
#define BATT_VOLT_NOW           7
#define BATT_CURR_NOW           9
#define BATT_TEMP               13
#define BATT_CHG_COUNTER        15
#define BATT_CYCLE_COUNT        16
#define BATT_CHG_FULL_DESIGN    17
#define BATT_CHG_FULL           18
#define BATT_TYPEC_CC_ORIENT    31

#define USB_ONLINE              0
#define USB_VOLT_NOW            1
#define USB_VOLT_MAX            2
#define USB_CURR_NOW            3
#define USB_CURR_MAX            4
#define USB_INPUT_CURR_LIMIT    5
#define USB_TYPE                6
#define USB_ADAP_TYPE           7
#define USB_TEMP                10
#define USB_REAL_TYPE           11
#define USB_TYPEC_COMPLIANT     12
#define USB_SCOPE               13

#define WLS_ONLINE              0
#define WLS_VOLT_NOW            1
#define WLS_CURR_NOW            3
#define WLS_TYPE                5

#define SOCCP_POLL_SECONDS      10
#define SOCCP_DEFAULT_ICL_MA    3000    /* boot-arg soccp_icl=MA (0: read-only, default 3000 mA with VBUS sag guard) */

struct smem_table_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, reserved[7];
};
struct smem_table {
	uint8_t magic[4];
	uint32_t version, count, reserved[5];
};
struct smem_partition {
	uint8_t magic[4];
	uint16_t host0, host1;
	uint32_t size, free_uncached, free_cached, reserved[3];
};
struct smem_entry {
	uint16_t canary, item;
	uint32_t size;
	uint16_t padding_data, padding_header;
	uint32_t reserved;
};
struct smem_item {
	uint32_t item, offset, size;
};

struct smp2p {
	uint32_t magic;
	uint32_t version;
	uint16_t local, remote, total, valid;
	uint32_t flags;
	struct {
		char name[16];
		uint32_t value;
	} entry[16];
};
#define SMP2P_MAGIC             0x504d5324

struct battmgr_message {
	uint32_t owner, type, opcode;
	uint32_t words[3];
};

static const volatile uint8_t *smem;
static vm_offset_t ipcc_base;
static uint32_t soccp_mode;

static LCK_GRP_DECLARE(soccp_lock_group, "hakios-soccp");
static LCK_MTX_DECLARE(glink_lock, &soccp_lock_group);

static inline void
settle(void)
{
	__asm__ volatile ("dsb sy");
}

static inline uint32_t
rd32(vm_offset_t addr)
{
	uint32_t v;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (v) : "r" (addr) : "memory");
	return v;
}

static inline void
wr32(vm_offset_t addr, uint32_t v)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (v), "r" (addr) : "memory");
}

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	uint32_t i = 0;

	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
		if (smem == NULL) {
			return false;
		}
	}
	if (offset + size > SMEM_SIZE) {
		return false;
	}
	if (((offset | (uintptr_t)to) & 3) == 0) {
		for (; i + 4 <= size; i += 4) {
			uint32_t word = *(const volatile uint32_t *)(const volatile void *)(smem + offset + i);

			memcpy((uint8_t *)to + i, &word, sizeof(word));
		}
	}
	for (; i < size; i++) {
		((uint8_t *)to)[i] = smem[offset + i];
	}
	return true;
}

static uint32_t
smem_word(uint32_t offset)
{
	return rd32((vm_offset_t)smem + offset);
}

static void
smem_poke(uint32_t offset, uint32_t value)
{
	wr32((vm_offset_t)smem + offset, value);
}

static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	struct smem_table table;
	struct smem_table_entry entry;
	struct smem_partition header;

	if (!smem_peek(SMEM_SIZE - 0x1000, &table, sizeof(table)) || memcmp(table.magic, "$TOC", 4) != 0 ||
	    table.version != 1 || table.count > 64) {
		return 0;
	}
	for (uint32_t i = 0; i < table.count; i++) {
		if (!smem_peek(SMEM_SIZE - 0x1000 + sizeof(table) + i * sizeof(entry), &entry, sizeof(entry)) ||
		    entry.offset == 0 || entry.size == 0) {
			continue;
		}
		if (!((entry.host0 == one && entry.host1 == other) || (entry.host0 == other && entry.host1 == one))) {
			continue;
		}
		if ((uint64_t)entry.offset + entry.size > SMEM_SIZE - 0x1000 ||
		    !smem_peek(entry.offset, &header, sizeof(header)) || memcmp(header.magic, "$PRT", 4) != 0 ||
		    header.size != entry.size) {
			return 0;
		}
		*cacheline = entry.cacheline;
		*size = entry.size;
		return entry.offset;
	}
	return 0;
}

static unsigned
smem_items(uint32_t partition, uint32_t cacheline, struct smem_item *found, unsigned max)
{
	struct smem_partition header;
	struct smem_entry entry;
	uint32_t at, step_back;
	unsigned count = 0;

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.size ||
	    header.free_cached > header.size) {
		return 0;
	}
	for (at = sizeof(header); at + sizeof(entry) <= header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY ||
		    entry.size > header.size) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at + sizeof(entry) + entry.padding_header;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (cacheline == 0 || (cacheline & (cacheline - 1))) {
		return count;
	}
	step_back = ((uint32_t)sizeof(entry) + cacheline - 1) & ~(cacheline - 1);
	for (at = header.size - step_back; at > header.free_cached && at < header.size;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY ||
		    entry.size > at) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at - entry.size;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		if (entry.size + step_back > at) {
			break;
		}
		at -= entry.size + step_back;
	}
	return count;
}

static uint32_t
smem_item(uint32_t item, uint32_t *size)
{
	static struct smem_item found[256];
	static const uint16_t hosts[2][2] = { { SMEM_US, SMEM_SOCCP }, { SMEM_GLOBAL, SMEM_GLOBAL } };

	for (unsigned h = 0; h < 2; h++) {
		uint32_t cacheline = 0, partition_size = 0;
		uint32_t partition = smem_partition(hosts[h][0], hosts[h][1], &cacheline, &partition_size);
		unsigned count = smem_items(partition, cacheline, found, 256);

		for (unsigned i = 0; i < count && i < 256; i++) {
			if (found[i].item == item) {
				*size = found[i].size;
				return found[i].offset;
			}
		}
	}
	return 0;
}

static void
soccp_probe_smem(void)
{
	static struct smem_item found[256];
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0;
	uint32_t partition = smem_partition(SMEM_US, SMEM_SOCCP, &cacheline, &size);
	struct smp2p words;
	uint32_t smp_size = 0, smp_at;

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		say("soccp: no SMEM partition for (0, %d)\n", SMEM_SOCCP);
		return;
	}
	unsigned count = smem_items(partition, cacheline, found, 256);
	say("soccp: SMEM partition (0, %d) at %#lx, %#x bytes (%u items)\n", SMEM_SOCCP,
	    SMEM_PHYS + partition, size, count);
	for (unsigned i = 0; i < count && i < 256; i++) {
		say("soccp:   item %u (%u bytes)\n", found[i].item, found[i].size);
	}
	smp_at = smem_item(ITEM_SMP2P_THEIRS, &smp_size);
	if (smp_at != 0 && smp_size >= sizeof(words) && smem_peek(smp_at, &words, sizeof(words)) &&
	    words.magic == SMP2P_MAGIC) {
		for (unsigned i = 0; i < words.valid && i < 16; i++) {
			say("soccp: SMP2P[%u]: %.16s = %#x\n", i, words.entry[i].name, words.entry[i].value);
		}
	} else {
		say("soccp: SMP2P item %u not ready (at %#x, size %u)\n", ITEM_SMP2P_THEIRS, smp_at, smp_size);
	}
}

/* ---- GLINK over SMEM (PMIC_RTR_SOCCP_APPS) ---------------------------------------------------------- */

static struct {
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;
	bool up, broken, agreed;
	uint32_t features;
	struct {
		const char *name;
		uint32_t ours, theirs;
		bool asked, acknowledged, open;
		struct {
			uint32_t id, size;
			bool there, in_use;
		} their_intents[32];
		struct {
			uint32_t size, fill;
			uint8_t *data;
		} our_intents[16];
		uint32_t our_intent_count;
	} pmic;
} glink = {
	.pmic = { .name = "PMIC_RTR_SOCCP_APPS", .ours = 1 },
};

static struct {
	volatile uint32_t answers, notices;
	uint32_t owner, opcode, property, value, result, length;
	uint8_t rx_buf[1056];
} battmgr;

static bool
glink_find(void)
{
	uint32_t size = 0;

	glink.descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (glink.descriptor == 0 || size != GLINK_DESCRIPTOR_SIZE) {
		say("soccp: GLINK descriptor (item %u) missing (at %#x, size %u)\n",
		    ITEM_GLINK_DESCRIPTOR, glink.descriptor, size);
		return false;
	}
	glink.ours = smem_item(ITEM_GLINK_OUR_QUEUE, &glink.ours_size);
	glink.theirs = smem_item(ITEM_GLINK_THEIR_QUEUE, &glink.theirs_size);
	if (glink.ours == 0 || glink.theirs == 0 || !glink_queues_usable(glink.ours_size, glink.theirs_size)) {
		say("soccp: GLINK queues unusable (ours %#x/%u, theirs %#x/%u)\n",
		    glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	say("soccp: GLINK queues ready: ours %u B (tail %#x head %#x), theirs %u B (tail %#x head %#x)\n",
	    glink.ours_size, smem_word(glink.descriptor + GLINK_OUR_TAIL), smem_word(glink.descriptor + GLINK_OUR_HEAD),
	    glink.theirs_size, smem_word(glink.descriptor + GLINK_THEIR_TAIL), smem_word(glink.descriptor + GLINK_THEIR_HEAD));
	return true;
}

static bool
glink_put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	volatile uint8_t *queue = (volatile uint8_t *)(uintptr_t)smem + glink.ours;
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD);
	uint32_t tail = smem_word(glink.descriptor + GLINK_OUR_TAIL);
	uint32_t length = first_length + second_length;
	uint32_t padded = (length + 7) & ~7u;

	if (!glink.up || glink_queue_room(head, tail, glink.ours_size) < padded) {
		return false;
	}
	(void)glink_queue_put(queue, glink.ours_size, head, first, first_length, second, second_length);
	settle();
	smem_poke(glink.descriptor + GLINK_OUR_HEAD, glink_queue_after(head, padded, glink.ours_size));
	settle();
	wr32(ipcc_base + IPCC_SEND, (IPCC_SOCCP << 16) | IPCC_GLINK);
	return true;
}

static void
glink_say(unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };

	if (!glink_put(&message, sizeof(message), more, more_length)) {
		say("soccp: glink: > cmd %u failed (queue full)\n", command);
	}
}

static bool
glink_offer(uint32_t size)
{
	uint32_t i = glink.pmic.our_intent_count;
	uint32_t words[2] = { size, i + 1 };

	if (i >= sizeof(glink.pmic.our_intents) / sizeof(glink.pmic.our_intents[0])) {
		return false;
	}
	if (glink.pmic.our_intents[i].data == NULL) {
		glink.pmic.our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (glink.pmic.our_intents[i].data == NULL) {
		return false;
	}
	glink.pmic.our_intents[i].size = size;
	glink.pmic.our_intents[i].fill = 0;
	glink.pmic.our_intent_count++;
	glink_say(GLINK_INTENT, glink.pmic.ours, 1, words, sizeof(words));
	return true;
}

static void
battmgr_input(const uint8_t *data, uint32_t length)
{
	uint32_t hdr[6] = { 0 };
	uint32_t copy_len = length < sizeof(battmgr.rx_buf) ? length : sizeof(battmgr.rx_buf);

	if (length < 12) {
		return;
	}
	memcpy(hdr, data, length < sizeof(hdr) ? length : sizeof(hdr));
	if (hdr[1] == BATTMGR_NOTICE) {
		if (battmgr.notices++ < 16) {
			say("soccp: notice owner %#x opcode %#x (%#x %#x %#x)\n",
			    hdr[0], hdr[2], hdr[3], hdr[4], hdr[5]);
		}
		return;
	}
	memcpy(battmgr.rx_buf, data, copy_len);
	battmgr.owner = hdr[0];
	battmgr.opcode = hdr[2];
	battmgr.property = hdr[3];
	battmgr.value = hdr[4];
	battmgr.result = hdr[5];
	battmgr.length = length;
	os_atomic_inc(&battmgr.answers, release);
}

static void
glink_pump(void)
{
	struct glink_message message;
	uint32_t words[4];
	char name[40];

	while (glink.up && !glink.broken) {
		uint32_t head = smem_word(glink.descriptor + GLINK_THEIR_HEAD);
		uint32_t tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);
		uint32_t waiting = glink_queue_unread(head, tail, glink.theirs_size);
		uint32_t length;

		if (waiting < sizeof(message)) {
			return;
		}
		glink_queue_peek(smem + glink.theirs, glink.theirs_size, tail, 0, &message, sizeof(message));
		if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			if (waiting < 16) {
				return;
			}
			glink_queue_peek(smem + glink.theirs, glink.theirs_size, tail, 8, words, 8);
			length = (uint32_t)glink_message_length(&message, words[0]);
		} else {
			length = (uint32_t)glink_message_length(&message, 0);
		}
		if (length > glink.theirs_size - 8) {
			say("soccp: glink: invalid rx length %u\n", length);
			glink.broken = true;
			return;
		}
		if (waiting < length) {
			return;
		}
		switch (message.command) {
		case GLINK_VERSION:
			if (message.param1 == GLINK_VERSION_1) {
				glink.features &= message.param2;
			}
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			glink_say(GLINK_VERSION_ACK, GLINK_VERSION_1, glink.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			if (message.param1 == GLINK_VERSION_1 && message.param2 == glink.features) {
				glink.agreed = true;
			} else if (message.param1 != 0) {
				glink.features &= message.param2;
				glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
			}
			break;
		case GLINK_OPEN:
			bzero(name, sizeof(name));
			glink_queue_peek(smem + glink.theirs, glink.theirs_size, tail, sizeof(message), name,
			    message.param2 < sizeof(name) - 1 ? message.param2 : sizeof(name) - 1);
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			if (strcmp(name, glink.pmic.name) == 0) {
				say("soccp: glink: SoCCP opened \"%s\" (theirs %u)\n", name, message.param1);
				glink.pmic.theirs = message.param1;
				glink_say(GLINK_OPEN_ACK, glink.pmic.theirs, 0, NULL, 0);
				if (!glink.pmic.asked) {
					uint32_t sz = (uint32_t)strlen(glink.pmic.name) + 1;

					bzero(name, sizeof(name));
					strlcpy(name, glink.pmic.name, sizeof(name));
					glink_say(GLINK_OPEN, glink.pmic.ours, sz, name, (sz + 7) & ~7u);
					glink.pmic.asked = true;
				}
			} else {
				say("soccp: glink: SoCCP opened \"%s\" (ignored)\n", name);
			}
			break;
		case GLINK_OPEN_ACK:
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			if (message.param1 == glink.pmic.ours) {
				glink.pmic.acknowledged = true;
			}
			break;
		case GLINK_INTENT:
			for (uint32_t i = 0; message.param1 == glink.pmic.theirs && i < message.param2; i++) {
				glink_queue_peek(smem + glink.theirs, glink.theirs_size, tail, 8 + 8 * i, words, 8);
				for (unsigned n = 0; n < 32; n++) {
					if (!glink.pmic.their_intents[n].there ||
					    glink.pmic.their_intents[n].id == words[1]) {
						glink.pmic.their_intents[n].there = true;
						glink.pmic.their_intents[n].in_use = false;
						glink.pmic.their_intents[n].size = words[0];
						glink.pmic.their_intents[n].id = words[1];
						break;
					}
				}
			}
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			break;
		case GLINK_DONE:
		case GLINK_DONE_REUSE:
			for (unsigned n = 0; message.param1 == glink.pmic.theirs && n < 32; n++) {
				if (glink.pmic.their_intents[n].there &&
				    glink.pmic.their_intents[n].id == message.param2) {
					glink.pmic.their_intents[n].in_use = false;
					glink.pmic.their_intents[n].there = (message.command == GLINK_DONE_REUSE);
				}
			}
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE: {
			uint32_t intent = message.param2 - 1;

			if (message.param1 == glink.pmic.theirs && intent < glink.pmic.our_intent_count &&
			    words[0] <= glink.pmic.our_intents[intent].size - glink.pmic.our_intents[intent].fill) {
				glink_queue_peek(smem + glink.theirs, glink.theirs_size, tail, 16,
				    glink.pmic.our_intents[intent].data + glink.pmic.our_intents[intent].fill,
				    words[0]);
				glink.pmic.our_intents[intent].fill += words[0];
			}
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			if (message.param1 == glink.pmic.theirs && intent < glink.pmic.our_intent_count &&
			    words[1] == 0) {
				battmgr_input(glink.pmic.our_intents[intent].data,
				    glink.pmic.our_intents[intent].fill);
				glink.pmic.our_intents[intent].fill = 0;
				glink_say(GLINK_DONE_REUSE, glink.pmic.ours, message.param2, NULL, 0);
			}
			break;
		}
		case GLINK_READ_NOTIFY:
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			wr32(ipcc_base + IPCC_SEND, (IPCC_SOCCP << 16) | IPCC_GLINK);
			break;
		case GLINK_CLOSE:
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			glink_say(GLINK_CLOSE_ACK, message.param1, 0, NULL, 0);
			if (message.param1 == glink.pmic.theirs) {
				glink.pmic.open = false;
				glink.pmic.theirs = 0;
			}
			break;
		default:
			smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
			    glink_queue_after(tail, length, glink.theirs_size));
			break;
		}
		if (glink.pmic.theirs != 0 && glink.pmic.acknowledged && !glink.pmic.open) {
			glink.pmic.open = true;
			say("soccp: glink: \"%s\" open both ways; offering intents\n", glink.pmic.name);
			for (unsigned n = 0; n < 6; n++) {
				glink_offer(0x200);
			}
			for (unsigned n = 0; n < 2; n++) {
				glink_offer(0x1000);
			}
		}
	}
}

static bool
glink_send_pmic(const void *data, uint32_t length)
{
	uint32_t words[4];
	int intent = -1;

	lck_mtx_lock(&glink_lock);
	if (!glink.up || !glink.pmic.open) {
		lck_mtx_unlock(&glink_lock);
		return false;
	}
	for (unsigned n = 0; n < 32; n++) {
		if (glink.pmic.their_intents[n].there && !glink.pmic.their_intents[n].in_use &&
		    glink.pmic.their_intents[n].size >= length) {
			intent = (int)n;
			break;
		}
	}
	if (intent < 0) {
		lck_mtx_unlock(&glink_lock);
		return false;
	}
	glink.pmic.their_intents[intent].in_use = true;
	words[0] = (GLINK_DATA & 0xffff) | ((glink.pmic.ours & 0xffff) << 16);
	words[1] = glink.pmic.their_intents[intent].id;
	words[2] = length;
	words[3] = 0;
	if (!glink_put(words, sizeof(words), data, length)) {
		glink.pmic.their_intents[intent].in_use = false;
		lck_mtx_unlock(&glink_lock);
		return false;
	}
	lck_mtx_unlock(&glink_lock);
	return true;
}

static bool
soccp_glink_rpc(uint32_t owner, uint32_t opcode, const void *tx, uint32_t tx_len,
    void *rx, uint32_t rx_cap, uint32_t *rx_len_out)
{
	uint32_t before = os_atomic_load(&battmgr.answers, acquire);

	if (!glink_send_pmic(tx, tx_len)) {
		return false;
	}
	for (unsigned ms = 0; ms < 1000; ms++) {
		if (os_atomic_load(&battmgr.answers, acquire) != before) {
			if (battmgr.owner != owner || battmgr.opcode != opcode) {
				before = battmgr.answers;
				continue;
			}
			uint32_t n = battmgr.length;
			if (rx != NULL && rx_cap > 0) {
				uint32_t c = n < rx_cap ? n : rx_cap;
				if (c > sizeof(battmgr.rx_buf)) {
					c = sizeof(battmgr.rx_buf);
				}
				memcpy(rx, battmgr.rx_buf, c);
			}
			if (rx_len_out != NULL) {
				*rx_len_out = n;
			}
			return true;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

static bool
battmgr_get(uint32_t opcode, uint32_t property, uint32_t *value)
{
	struct battmgr_message q = { BATTMGR_OWNER, BATTMGR_REQUEST, opcode, { 0, property, 0 } };
	uint32_t before = os_atomic_load(&battmgr.answers, acquire);

	/* read-only probe: never a SET opcode (0x31 / 0x33 / 0x35) */
	if (opcode != BATTMGR_BATTERY_GET && opcode != BATTMGR_USB_GET && opcode != BATTMGR_WLS_GET) {
		return false;
	}

	if (!glink_send_pmic(&q, sizeof(q))) {
		return false;
	}
	for (unsigned ms = 0; ms < 1000; ms++) {
		if (os_atomic_load(&battmgr.answers, acquire) != before) {
			if (battmgr.owner != BATTMGR_OWNER || battmgr.opcode != opcode ||
			    battmgr.property != property || battmgr.length < sizeof(struct battmgr_message)) {
				before = battmgr.answers;
				continue;
			}
			if (battmgr.result != 0) {
				return false;
			}
			*value = battmgr.value;
			return true;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

static bool
battmgr_set(uint32_t opcode, uint32_t property, uint32_t value)
{
	struct battmgr_message q = { BATTMGR_OWNER, BATTMGR_REQUEST, opcode, { 0, property, value } };
	uint32_t before = os_atomic_load(&battmgr.answers, acquire);

	/* Only allow setting USB_INPUT_CURR_LIMIT via BATTMGR_USB_SET */
	if (opcode != BATTMGR_USB_SET || property != USB_INPUT_CURR_LIMIT) {
		return false;
	}
	if (!glink_send_pmic(&q, sizeof(q))) {
		return false;
	}
	for (unsigned ms = 0; ms < 1000; ms++) {
		if (os_atomic_load(&battmgr.answers, acquire) != before) {
			if (battmgr.owner != BATTMGR_OWNER || battmgr.opcode != opcode ||
			    battmgr.property != property || battmgr.length < sizeof(struct battmgr_message)) {
				before = battmgr.answers;
				continue;
			}
			return battmgr.result == 0;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

/*
 * Ported from nx789j-hackios redwood_adsp.c (battmgr_input_limit):
 * Unlock firmware's conservative 500 mA USB input current limit via BATTMGR_USB_SET(USB_INPUT_CURR_LIMIT),
 * with VBUS sag backoff (< 4.4 V falls back to 500 mA) and refusal guard.
 */
static void
soccp_input_limit(uint32_t usb_icl, uint32_t usb_volt, bool ext_now)
{
	static uint32_t wanted_ma = ~0u;
	static bool backed_off;
	static unsigned refused, writes;
	uint32_t want_ua;

	if (wanted_ma == ~0u) {
		wanted_ma = SOCCP_DEFAULT_ICL_MA;
		PE_parse_boot_argn("soccp_icl", &wanted_ma, sizeof(wanted_ma));
		if (wanted_ma > 3000) {
			wanted_ma = 3000;
		}
	}
	if (wanted_ma == 0 || refused >= 3) {
		return;
	}
	if (!ext_now) {
		backed_off = false;
		refused = 0;
		return;
	}
	if (usb_volt > 0 && usb_volt < 4400000 && usb_icl >= 1500000 && !backed_off) {
		backed_off = true;
		say("soccp: battmgr: VBUS sagged to %u uV under %u uA; backing off to 500 mA\n", usb_volt, usb_icl);
	}
	want_ua = (backed_off ? (wanted_ma < 500 ? wanted_ma : 500) : wanted_ma) * 1000;
	if (usb_icl + 25000 >= want_ua && usb_icl <= want_ua + 25000) {
		return;
	}
	bool ok = battmgr_set(BATTMGR_USB_SET, USB_INPUT_CURR_LIMIT, want_ua);
	uint32_t now = 0;
	(void)battmgr_get(BATTMGR_USB_GET, USB_INPUT_CURR_LIMIT, &now);
	if (!ok || now + 25000 < want_ua || now > want_ua + 25000) {
		refused++;
	}
	if (writes++ < 6 || refused >= 3) {
		say("soccp: battmgr: USB ICL %u -> %u uA: %s (now %u uA)%s\n", usb_icl, want_ua,
		    ok ? "ok" : "FAIL", now, refused >= 3 ? " [stopped asking]" : "");
	}
}

static void
soccp_link_thread(__unused void *param, __unused wait_result_t result)
{
	for (;;) {
		lck_mtx_lock(&glink_lock);
		glink_pump();
		lck_mtx_unlock(&glink_lock);
		delay_for_interval(5, NSEC_PER_MSEC);
	}
}

static void
soccp_battmgr_thread(__unused void *param, __unused wait_result_t result)
{
	char name[40];
	uint32_t sz;

	for (unsigned ms = 0; ms < 5000 && !glink.agreed; ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	if (!glink.agreed) {
		say("soccp: GLINK version not agreed within 5 s; probing open anyway\n");
	}
	lck_mtx_lock(&glink_lock);
	if (!glink.pmic.asked) {
		sz = (uint32_t)strlen(glink.pmic.name) + 1;
		bzero(name, sizeof(name));
		strlcpy(name, glink.pmic.name, sizeof(name));
		glink_say(GLINK_OPEN, glink.pmic.ours, sz, name, (sz + 7) & ~7u);
		glink.pmic.asked = true;
	}
	lck_mtx_unlock(&glink_lock);

	for (unsigned ms = 0; ms < 10000 && !glink.pmic.open; ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	if (!glink.pmic.open) {
		say("soccp: \"%s\" did not open within 10 s (theirs %u, ack %d)\n",
		    glink.pmic.name, glink.pmic.theirs, glink.pmic.acknowledged);
		thread_terminate(current_thread());
	}

	if (soccp_mode >= 2) {
		uint32_t req16[4] = { BATTMGR_OWNER, BATTMGR_REQUEST, 0, 0 };
		uint32_t usbc_req[16] = { 0 };
		uint32_t resp[24] = { 0 };
		uint32_t rlen = 0;

		req16[2] = BATTMGR_GET_PRESENT_OP;
		if (soccp_glink_rpc(BATTMGR_OWNER, BATTMGR_GET_PRESENT_OP, req16, 16, resp, sizeof(resp), &rlen)) {
			say("soccp: op 0x0 len %u: %#x\n", rlen, resp[3]);
		}
		req16[2] = BATTMGR_INIT_OP;
		if (soccp_glink_rpc(BATTMGR_OWNER, BATTMGR_INIT_OP, req16, 12, resp, sizeof(resp), &rlen)) {
			say("soccp: op 0x47 len %u: %#x\n", rlen, resp[3]);
		}
		req16[2] = BATTMGR_GET_INFO_OP;
		if (soccp_glink_rpc(BATTMGR_OWNER, BATTMGR_GET_INFO_OP, req16, 16, resp, sizeof(resp), &rlen)) {
			say("soccp: op 0x9 len %u: %u %u %u %u %u %u\n",
			    rlen, resp[3], resp[4], resp[5], resp[6], resp[7], resp[8]);
		}
		req16[2] = BATTMGR_GET_STATUS_OP;
		if (soccp_glink_rpc(BATTMGR_OWNER, BATTMGR_GET_STATUS_OP, req16, 16, resp, sizeof(resp), &rlen)) {
			say("soccp: op 0x1 len %u: %u %u %d %u %u %u %u\n",
			    rlen, resp[3], resp[4], (int32_t)resp[5], resp[6], resp[7], resp[8], resp[9]);
		}
		usbc_req[0] = PMIC_GLINK_OWNER_USBC;
		usbc_req[1] = BATTMGR_REQUEST;
		usbc_req[2] = USBC_STATUS_READ_OP;
		if (soccp_glink_rpc(PMIC_GLINK_OWNER_USBC, USBC_STATUS_READ_OP, usbc_req, 48, resp, sizeof(resp), &rlen)) {
			say("soccp: usbc 0x14 len %u: %#x %#x %#x %#x %#x %#x\n",
			    rlen, resp[3], resp[4], resp[5], resp[6], resp[7], resp[8]);
		}
		usbc_req[2] = USBC_UCSI_READ_OP;
		if (soccp_glink_rpc(PMIC_GLINK_OWNER_USBC, USBC_UCSI_READ_OP, usbc_req, 64, resp, sizeof(resp), &rlen)) {
			say("soccp: ucsi 0x11 len %u: %#x %#x %#x %#x\n",
			    rlen, resp[3], resp[4], resp[5], resp[6]);
		}
		for (uint32_t p = 0; p < 32; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_BATTERY_GET, p, &v);

			say("soccp: battmgr: BATT[%u]: %s %u (%d)\n", p, ok ? "ok" : "NO", v, (int)v);
		}
		for (uint32_t p = 0; p < 16; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_USB_GET, p, &v);

			say("soccp: battmgr: USB[%u]: %s %u (%d)\n", p, ok ? "ok" : "NO", v, (int)v);
		}
		for (uint32_t p = 0; p < 16; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_WLS_GET, p, &v);

			say("soccp: battmgr: WLS[%u]: %s %u (%d)\n", p, ok ? "ok" : "NO", v, (int)v);
		}
	}

	for (unsigned round = 0;; round++) {
		struct hakios_battery_state b = { .size = sizeof(b) };
		uint32_t capacity = 0, status = 0, present = 0, volt = 0, curr = 0, temp = 0;
		uint32_t usb = 0, usb_type = 0, usb_volt = 0, usb_curr = 0;
		uint32_t usb_vmax = 0, usb_cmax = 0, usb_icl = 0, usb_adap = 0, usb_real = 0;
		uint32_t wls = 0, wls_type = 0, wls_volt = 0, wls_curr = 0;
		uint32_t charge = 0;
		static uint32_t full, design, cycles;
		uint32_t req16[4] = { BATTMGR_OWNER, BATTMGR_REQUEST, BATTMGR_GET_STATUS_OP, 0 };
		uint32_t st[12] = { 0 };
		uint32_t rlen = 0;

		if (full == 0 || round % 30 == 0) {
			uint32_t info_req[4] = { BATTMGR_OWNER, BATTMGR_REQUEST, BATTMGR_GET_INFO_OP, 0 };
			uint32_t info[16] = { 0 };
			uint32_t ilen = 0;

			if (soccp_glink_rpc(BATTMGR_OWNER, BATTMGR_GET_INFO_OP, info_req, 16, info, sizeof(info), &ilen) &&
			    ilen >= 24 && info[5] > 0) {
				full = info[5];
			}
		}

		bool bulk_ok = soccp_glink_rpc(BATTMGR_OWNER, BATTMGR_GET_STATUS_OP, req16, 16, st, sizeof(st), &rlen) &&
		    rlen >= 40;
		bool good = !bulk_ok &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_CAPACITY, &capacity) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_STATUS, &status) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_PRESENT, &present) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_VOLT_NOW, &volt) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_CURR_NOW, &curr) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_TEMP, &temp) &&
		    battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &usb);

		if (bulk_ok) {
			uint32_t rem = st[4];
			int32_t rate = (int32_t)st[5];
			uint32_t v_mv = st[6];
			uint32_t t_dk = st[9];

			(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_STATUS, &present);
			(void)battmgr_get(BATTMGR_WLS_GET, WLS_ONLINE, &wls);
			(void)battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &usb);
			(void)battmgr_get(BATTMGR_USB_GET, USB_INPUT_CURR_LIMIT, &usb_icl);
			(void)battmgr_get(BATTMGR_USB_GET, USB_VOLT_NOW, &usb_volt);
			soccp_input_limit(usb_icl, usb_volt, true);

			b.percent_hundredths = (full > 0) ? (int32_t)((uint64_t)rem * 10000ULL / full) : 0;
			b.voltage_uv = (int32_t)(v_mv * 1000U);
			b.current_ua = (v_mv > 0) ? (int32_t)((int64_t)rate * 1000000LL / (int64_t)v_mv) : 0;
			b.temperature_hundredths = (int32_t)t_dk * 10 - 27315;
			b.present = (present != 0 || v_mv > 2000);
			b.external = (usb != 0 || wls != 0 || st[3] != 0);
			b.status = (int32_t)st[3];
			b.charge_uah = (int32_t)rem;
			b.full_uah = (int32_t)full;
			hakios_battery_report(&b);
			if (round < 3 || round % 12 == 0) {
				say("soccp: bulk soc=%d.%02d%% v=%u mV i=%d uA t=%d.%02d C st=%u full=%u usb=%u wls=%u\n",
				    b.percent_hundredths / 100, b.percent_hundredths % 100,
				    v_mv, b.current_ua,
				    b.temperature_hundredths / 100,
				    (b.temperature_hundredths < 0 ? -b.temperature_hundredths : b.temperature_hundredths) % 100,
				    st[3], full, usb, wls);
			}
		} else if (good) {
			(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_COUNTER, &charge);
			(void)battmgr_get(BATTMGR_WLS_GET, WLS_ONLINE, &wls);
			if (usb) {
				(void)battmgr_get(BATTMGR_USB_GET, USB_TYPE, &usb_type);
				(void)battmgr_get(BATTMGR_USB_GET, USB_VOLT_NOW, &usb_volt);
				(void)battmgr_get(BATTMGR_USB_GET, USB_VOLT_MAX, &usb_vmax);
				(void)battmgr_get(BATTMGR_USB_GET, USB_CURR_NOW, &usb_curr);
				(void)battmgr_get(BATTMGR_USB_GET, USB_CURR_MAX, &usb_cmax);
				(void)battmgr_get(BATTMGR_USB_GET, USB_INPUT_CURR_LIMIT, &usb_icl);
				(void)battmgr_get(BATTMGR_USB_GET, USB_ADAP_TYPE, &usb_adap);
				(void)battmgr_get(BATTMGR_USB_GET, USB_REAL_TYPE, &usb_real);
				soccp_input_limit(usb_icl, usb_volt, true);
			} else {
				soccp_input_limit(0, 0, false);
			}
			if (wls) {
				(void)battmgr_get(BATTMGR_WLS_GET, WLS_TYPE, &wls_type);
				(void)battmgr_get(BATTMGR_WLS_GET, WLS_VOLT_NOW, &wls_volt);
				(void)battmgr_get(BATTMGR_WLS_GET, WLS_CURR_NOW, &wls_curr);
			}
			if (round % 30 == 0 || full == 0) {
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL, &full);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL_DESIGN, &design);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CYCLE_COUNT, &cycles);
			}
			b.percent_hundredths = (int32_t)capacity;
			b.voltage_uv = (int32_t)volt;
			b.current_ua = (int32_t)curr;
			b.temperature_hundredths = (int32_t)temp;
			b.present = present != 0;
			b.external = (usb != 0 || wls != 0);
			b.status = (int32_t)status;
			b.charge_uah = (int32_t)charge;
			b.full_uah = (int32_t)full;
			b.design_uah = (int32_t)design;
			b.cycles = (int32_t)cycles;
			b.usb_type = (int32_t)(usb ? usb_type : wls_type);
			b.usb_voltage_uv = (int32_t)(usb ? usb_volt : wls_volt);
			b.usb_current_ua = (int32_t)(usb ? usb_curr : wls_curr);
			hakios_battery_report(&b);
		}
		if (round < 3 || round % 6 == 0 || !good) {
			say("soccp: battmgr: %s cap=%u%% status=%u V=%d uV I=%d uA T=%d cC usb=%u(type=%u,real=%u,adap=%u,%u/%u uV,%u/%u uA,icl=%u) wls=%u(%u,%u uV,%u uA)\n",
			    good ? "ok" : "FAIL", capacity / 100, status, (int)volt, (int)curr, (int)temp,
			    usb, usb_type, usb_real, usb_adap, usb_volt, usb_vmax, usb_curr, usb_cmax, usb_icl,
			    wls, wls_type, wls_volt, wls_curr);
		}
		delay_for_interval(SOCCP_POLL_SECONDS * 1000, NSEC_PER_MSEC);
	}
}

void
hakios_soccp_init(void)
{
	thread_t link_thr, batt_thr;

	if (!PE_parse_boot_argn("soccp", &soccp_mode, sizeof(soccp_mode)) || soccp_mode == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		say("soccp: disabled (not an SM8850 board)\n");
		return;
	}
	ipcc_base = ml_io_map(IPCC_PHYS, IPCC_SIZE);
	if (ipcc_base == 0) {
		say("soccp: failed to map IPCC\n");
		return;
	}
	soccp_probe_smem();
	if (!glink_find()) {
		return;
	}
	glink.up = true;
	/* Send GLINK version 1 handshake to SoCCP */
	glink_say(GLINK_VERSION, GLINK_VERSION_1, 0, NULL, 0);
	if (kernel_thread_start(soccp_link_thread, NULL, &link_thr) == KERN_SUCCESS) {
		thread_deallocate(link_thr);
	}
	if (kernel_thread_start(soccp_battmgr_thread, NULL, &batt_thr) == KERN_SUCCESS) {
		thread_deallocate(batt_thr);
	}
}
