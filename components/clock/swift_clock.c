/*
 * Swift's timers at the phone's own clock.
 *
 * iOS 27's libswift_Concurrency turns the deadline of a sleeping task (Task.sleep, a debounce, a timeout) from
 * nanoseconds since the start into ticks with a constant 3/125: 24 MHz, the clock of every Apple device. This phone's
 * runs at 19.2 MHz, so a deadline came out 25 % too far from the START, not from now: each such sleep lasted a quarter of
 * the time the phone had been on longer than asked for (Settings' search: 22 s after a minute and a half, 70 s after
 * five). libdispatch asks for the timebase and is right; _swift_dispatchEnqueueWithDeadline is the one place in the shared
 * cache that does not. It gets the real timebase here, in the programs this library is loaded into.
 *
 * 24A437 only: every word is compared first, and another build is left as it is.
 */
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "swift_clock.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

__attribute__((constructor)) static void
swift_clock_fix(void)
{
	mach_timebase_info_data_t tb;
	uint32_t words[SWIFT_CLOCK_WORDS];
	size_t length = 0;
	const uint8_t *cache = _dyld_get_shared_cache_range(&length);
	const uint64_t offset = SWIFT_CLOCK_ADDRESS - SWIFT_CLOCK_CACHE;
	uint32_t *place;
	vm_address_t page;

	if (cache == NULL || length < offset + sizeof(words) || mach_timebase_info(&tb) != KERN_SUCCESS ||
	    !swift_clock_words(tb.numer, tb.denom, words)) {
		return;
	}
	place = (uint32_t *)(uintptr_t)(cache + offset);
	if (memcmp(place, swift_clock_was, sizeof(swift_clock_was)) != 0) {
		return;
	}
	page = (vm_address_t)place & ~(vm_address_t)(vm_page_size - 1);
	/* (a private copy of the one page; still executable while it is written, if the kernel lets it be) */
	if (vm_protect(mach_task_self(), page, vm_page_size, false,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | VM_PROT_COPY) != KERN_SUCCESS &&
	    vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return;
	}
	memcpy(place, words, sizeof(words));
	vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(place, sizeof(words));
}
