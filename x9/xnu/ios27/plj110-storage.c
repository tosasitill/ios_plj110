/* PLJ110 board services needed before the first root mount. */
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <os/atomic_private.h>
#include <vm/vm_kern_xnu.h>
#include "plj110_ufs/ufs_platform.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
int plj110_early_is(void);
int plj110_arg(const char *, int);
void plj110_log_append(const char *, int);
uint32_t plj110_log_copy(uint64_t *, char *, uint32_t);
void plj110_storage_late_init(void);
void plj110_storage_log_init(void);

static const char board_tag[] __attribute__((used)) = "HelioDarwin-PLJ110-0186\n";

int
plj110_early_is(void)
{
	DTEntry root;
	const void *data;
	unsigned size;
	if (SecureDTLookupEntry(NULL, "/", &root) != kSuccess ||
	    SecureDTGetProperty(root, "compatible", &data, &size) != kSuccess) {
		return 0;
	}
	const char *p = data;
	while (size) {
		size_t n = strnlen(p, size);
		if (n == size) {
			return 0;
		}
		if (strcmp(p, "mediatek,MT6993") == 0) {
			return 1;
		}
		p += n + 1;
		size -= n + 1;
	}
	return 0;
}

int
plj110_arg(const char *key, int fallback)
{
	int value;
	return PE_parse_boot_argn(key, &value, sizeof(value)) ? value : fallback;
}

/* Keep a bounded console history for the existing extent log consumer. */
#define LOG_CAPACITY (4U << 20)
/* The collection has a fixed gap before the first retained KEXT. Keep
 * only a small early ring there. The full ring is allocated before UFS attach. */
static char early_history[65536];
static char * _Atomic history;
static uint64_t _Atomic log_end;
static uint64_t log_floor;

void
plj110_storage_log_init(void)
{
	vm_offset_t address;
	if (os_atomic_load(&history, acquire)) {
		return;
	}
	if (kmem_alloc(kernel_map, &address, LOG_CAPACITY, KMA_DATA | KMA_ZERO |
	    KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		panic("PLJ110 RAM: cannot allocate storage log");
	}
	char *ring = (char *)address;
	uint64_t end = os_atomic_load(&log_end, relaxed);
	uint64_t begin = end > sizeof(early_history) ? end - sizeof(early_history) : 0;
	log_floor = begin;
	for (uint64_t i = begin; i < end; ++i) {
		ring[i % LOG_CAPACITY] = early_history[i % sizeof(early_history)];
	}
	os_atomic_store(&history, ring, release);
}

void
plj110_log_append(const char *bytes, int count)
{
	if (count <= 0) {
		return;
	}
	uint64_t start = os_atomic_add_orig(&log_end, (uint64_t)count, relaxed);
	char *ring = os_atomic_load(&history, acquire);
	for (int i = 0; i < count; i++) {
		if (ring) {
			ring[(start + i) % LOG_CAPACITY] = bytes[i];
		} else {
			early_history[(start + i) % sizeof(early_history)] = bytes[i];
		}
	}
}

uint32_t
plj110_log_copy(uint64_t *pos, char *out, uint32_t limit)
{
	char *ring = os_atomic_load(&history, acquire);
	uint64_t end = os_atomic_load(&log_end, relaxed);
	uint64_t capacity = ring ? LOG_CAPACITY : sizeof(early_history);
	if (ring && *pos < log_floor) {
		*pos = log_floor;
	}
	if (*pos > end) {
		return 0;
	}
	if (end - *pos > capacity) {
		*pos = end - capacity;
	}
	uint32_t count = MIN((uint64_t)limit, end - *pos);
	for (uint32_t i = 0; i < count; i++) {
		out[i] = (ring ? ring : early_history)[(*pos + i) % capacity];
	}
	*pos += count;
	return count;
}

#include "plj110-storage-power.inc"

void
plj110_storage_late_init(void)
{
	static bool started;
	if (!started && plj110_early_is()) {
		started = true;
		dvfsrc_setup();
		plj110_ufs_late_high();
	}
}
