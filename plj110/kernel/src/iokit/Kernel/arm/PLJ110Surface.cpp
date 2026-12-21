/*
 * Built-in IOSurface for PLJ110.
 *
 * Apple's IOSurface kext is closed. IOSurface.framework (iOS 16.7) finds
 * IOServiceNameMatching("IOCoreSurfaceRoot"), opens it with type 0 and
 * talks to the user client below:
 *
 *   sel 13  limits: struct out 0x18, u16 at +0x16 must be 1 (ABI version),
 *           +0 offset alignment mask, +4 bytes-per-row alignment mask
 *           24A446 requests 0x28 with the version at +0x22.
 *   sel 0   create: scalar [parent id], struct in = serialized property
 *           dictionary (binary or XML), struct out = lock result (0xa68 or 0xc68)
 *   sel 4   lookup by id: scalar [id], struct out = lock result
 *   sel 34  lookup by mach port: scalar [port name], struct out = lock result
 *   sel 35  create mach port: scalars [id, options], scalar out [port name]
 *   traps   0/1 use count +/- (id, category), 2 lock / 3 unlock
 *           (id, options, &seed), 4/5 release (id)
 *
 * The lock result tells the library where the surface lives in the
 * caller's address space: +0 pixels, +8 shared state page (registry id,
 * seed at +0xc), +0x10 timestamps, then id, sizes and geometry (layout in
 * plj110_surface_fill_result). Every surface is wired kernel memory mapped
 * into each task that creates or looks it up; mappings are counted per
 * client and dropped on release or close.
 *
 * Values (9/10/11) live in a dictionary per surface, their seed and size in
 * the state page (+0x20/+0x28); bulk attachments (27: colour space, transfer
 * function...) are kept at +0x30 of the state page, where the framework reads
 * them; purgeability (20), accelerator binding (12) and the YCbCr matrix (5)
 * are remembered. Notifications, ownership and timestamps are accepted and
 * ignored (logged once per selector).
 */
#include "PLJ110Surface.h"

#if defined(PLJ110)
#include "PLJ110Board.h"
#include "PLJ110DisplayGeometry.h"
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSSerialize.h>
#include <sys/proc.h>

enum {
	kPLJ110SurfaceCreate             = 0,
	kPLJ110SurfaceLookup             = 4,
	kPLJ110SurfaceSetYCbCrMatrix     = 5,
	kPLJ110SurfaceWrapClientImage    = 6,
	kPLJ110SurfaceWrapClientMemory   = 7,
	kPLJ110SurfaceSetValue           = 9,
	kPLJ110SurfaceCopyValue          = 10,
	kPLJ110SurfaceRemoveValue        = 11,
	kPLJ110SurfaceBindAccel          = 12,
	kPLJ110SurfaceSetPurgeable       = 20,
	kPLJ110SurfaceSetBulkAttachments = 27,
	kPLJ110SurfaceLimits             = 13,
	kPLJ110SurfaceLookupFromPort     = 34,
	kPLJ110SurfaceCreatePort         = 35,
};

enum {
	kPLJ110SurfaceTrapIncrementUse   = 0,
	kPLJ110SurfaceTrapDecrementUse   = 1,
	kPLJ110SurfaceTrapLock           = 2,
	kPLJ110SurfaceTrapUnlock         = 3,
	kPLJ110SurfaceTrapRelease        = 4,
	kPLJ110SurfaceTrapReleaseFailed  = 5,
};

#define PLJ110_SURFACE_RESULT_SIZE       0xa68
#define PLJ110_SURFACE_RESULT_27         0xc68
static_assert(0x88 + PLJ110_SURFACE_MAX_PLANES * 0x98 == PLJ110_SURFACE_RESULT_27,
    "24A446 plane table size");
#define PLJ110_SURFACE_MAX_ID            4096
#define PLJ110_SURFACE_MAX_DIM           16384
#define PLJ110_SURFACE_MAX_ALLOC         (256u << 20)
#define PLJ110_SURFACE_MAX_PROPS         (64u << 10)
#define PLJ110_SURFACE_ROW_ALIGN         64
#define PLJ110_SURFACE_TIMESTAMPS        0x800   /* offset in the state page */
#define PLJ110_SURFACE_STATE_SEED        0xc     /* u32 in the state page */
#define PLJ110_SURFACE_STATE_ACCEL       0x8     /* u16 accelerator id, u16 sub id */
#define PLJ110_SURFACE_STATE_VSEED       0x20    /* u32 values seed */
#define PLJ110_SURFACE_STATE_YCBCR       0x24    /* u32 */
#define PLJ110_SURFACE_STATE_VSIZE       0x28    /* u32 room the values need when fetched, 0: none */
#define PLJ110_SURFACE_STATE_BULK        0x30    /* 0x70 bytes of bulk attachments */
#define PLJ110_SURFACE_BULK_SIZE         0x70
#define PLJ110_SURFACE_STATE_BULK_IOS27  0x34    /* 0x84 bytes of bulk attachments on iOS 27 */
#define PLJ110_SURFACE_BULK_SIZE_IOS27   0x84
#define kIOSurfaceLockReadOnly          0x1

static IOLock       *plj110_surface_lock;
static PLJ110Surface *plj110_surface_table[PLJ110_SURFACE_MAX_ID];
static uint32_t      plj110_surface_users[PLJ110_SURFACE_MAX_ID];
static uint32_t      plj110_surface_next_id = 1;
static uint32_t      plj110_surface_creates_logged;
static uint64_t      plj110_surface_wired;       /* bytes of buffer surfaces */
#define PLJ110_SURFACE_WIRED_MAX         (1536ull << 20)

/* topaz scanout: at most 6 contiguous 16 MiB surfaces */
#define PLJ110_SCANOUT_SLOT      (16u << 20)
#define PLJ110_SCANOUT_SLOTS     6
static uint32_t plj110_scanout_used;             /* bit per slot, plj110_surface_lock */
static uint32_t plj110_scanout_w[2], plj110_scanout_h[2];
static int      plj110_scanout_enabled = -1;

void
plj110_scanout_set_geometry(uint32_t w1, uint32_t h1, uint32_t w2, uint32_t h2)
{
	plj110_scanout_w[0] = w1;
	plj110_scanout_h[0] = h1;
	plj110_scanout_w[1] = w2;
	plj110_scanout_h[1] = h2;
}

static bool
plj110_scanout_eligible(const PLJ110Surface *s)
{
	if (plj110_scanout_enabled < 0) {
		int on = 1;
		PE_parse_boot_argn("plj110fb_direct", &on, sizeof(on));
		plj110_scanout_enabled = on;
	}
	if (!plj110_scanout_enabled || s->bytesPerElement != 4 || s->planeCount > 1 ||
	    s->elementWidth != 1 || s->elementHeight != 1 || s->allocSize > PLJ110_SCANOUT_SLOT) {
		return false;
	}
	for (int i = 0; i < 2; i++) {
		if (plj110_scanout_w[i] && s->width == plj110_scanout_w[i] && s->height == plj110_scanout_h[i]) {
			return true;
		}
	}
	return false;
}

static int
plj110_scanout_alloc_slot(void)
{
	int slot = -1;
	IOLockLock(plj110_surface_lock);
	for (int i = 0; i < PLJ110_SCANOUT_SLOTS; i++) {
		if (!(plj110_scanout_used & (1u << i))) {
			plj110_scanout_used |= 1u << i;
			slot = i;
			break;
		}
	}
	IOLockUnlock(plj110_surface_lock);
	return slot;
}

static void
plj110_scanout_free_slot(int slot)
{
	if (slot < 0) {
		return;
	}
	IOLockLock(plj110_surface_lock);
	plj110_scanout_used &= ~(1u << slot);
	IOLockUnlock(plj110_surface_lock);
}

OSDefineMetaClassAndStructors(PLJ110Surface, OSObject);

void
PLJ110Surface::free()
{
	if (OSDynamicCast(IOBufferMemoryDescriptor, memory) != NULL) {
		OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&plj110_surface_wired);
	}
	OSSafeReleaseNULL(kernelMap);
	OSSafeReleaseNULL(values);
	if (wrapped && memory != NULL) {
		memory->complete();
	}
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(state);
	plj110_scanout_free_slot(scanoutSlot);
	scanoutSlot = -1;
	OSObject::free();
}

uintptr_t
PLJ110Surface::kernelAddress()
{
	IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, memory);
	if (buffer != NULL) {
		return (uintptr_t)buffer->getBytesNoCopy();
	}
	IOLockLock(plj110_surface_lock);
	if (kernelMap == NULL && memory != NULL) {
		kernelMap = memory->map(scanoutPhys || wrapped ? kIOMapDefaultCache : kIOMapWriteCombineCache);
	}
	IOLockUnlock(plj110_surface_lock);
	return kernelMap != NULL ? (uintptr_t)kernelMap->getVirtualAddress() : 0;
}

static uint32_t *
plj110_surface_seed(PLJ110Surface *s)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + PLJ110_SURFACE_STATE_SEED);
}

/*
 * plj110lc pixel-mapping table: {task, user range, surface id} for every client
 * mapping of a non-wrapped, cacheable surface, so the render service can tell
 * that an ImportHost range covers ALL of an IOSurface's pixels. Under
 * plj110_surface_lock. A full table only means no linkage (full maintenance).
 */
struct PLJ110SurfaceMapping { task_t task; IOMemoryMap *map; uint64_t base, length; uint32_t id; };
static PLJ110SurfaceMapping plj110_surface_maps[1024];
static unsigned plj110_surface_map_count;
static void
plj110_surface_map_add(task_t task, IOMemoryMap *map, PLJ110Surface *s)
{
	if (task == NULL || map == NULL || s == NULL || s->wrapped || s->scanoutPhys || s->mapCache != kIOMapDefaultCache) {
		return;
	}
	IOLockLock(plj110_surface_lock);
	if (plj110_surface_map_count < sizeof(plj110_surface_maps) / sizeof(plj110_surface_maps[0])) {
		plj110_surface_maps[plj110_surface_map_count++] = { task, map, map->getAddress(), map->getLength(), s->id };
	}
	IOLockUnlock(plj110_surface_lock);
}
static void
plj110_surface_map_remove(IOMemoryMap *map)
{
	if (map == NULL || plj110_surface_lock == NULL) {
		return;
	}
	IOLockLock(plj110_surface_lock);
	for (unsigned i = 0; i < plj110_surface_map_count; i++) {
		if (plj110_surface_maps[i].map == map) {
			plj110_surface_maps[i] = plj110_surface_maps[--plj110_surface_map_count];
			break;
		}
	}
	IOLockUnlock(plj110_surface_lock);
}
uint32_t
plj110_surface_mapping_id(task_t task, uint64_t addr, uint64_t bytes)
{
	uint32_t id = 0;
	if (task == NULL || !bytes || addr + bytes < addr || plj110_surface_lock == NULL) {
		return 0;
	}
	IOLockLock(plj110_surface_lock);
	for (unsigned i = 0; i < plj110_surface_map_count; i++) {
		const PLJ110SurfaceMapping &m = plj110_surface_maps[i];
		/* gpuCleanSeed belongs to the entire surface, not this import. A
		 * plane/subrange clean must never qualify other, untouched planes or
		 * aliases for the same seed. Partial imports keep ordinary maintenance. */
		if (m.task == task && addr == m.base && bytes == m.length) {
			id = m.id;
			break;
		}
	}
	IOLockUnlock(plj110_surface_lock);
	return id;
}
bool
plj110_surface_task_mapping(task_t task, uint32_t id, uint64_t *base, uint64_t *length)
{
	bool found = false;
	if (task == NULL || id == 0 || base == NULL || length == NULL || plj110_surface_lock == NULL) {
		return false;
	}
	IOLockLock(plj110_surface_lock);
	for (unsigned i = 0; i < plj110_surface_map_count; i++) {
		const PLJ110SurfaceMapping &m = plj110_surface_maps[i];
		if (m.task == task && m.id == id) {
			*base = m.base;
			*length = m.length;
			found = true;
			break;
		}
	}
	IOLockUnlock(plj110_surface_lock);
	return found;
}
bool
plj110_surface_gpu_needs_clean(uint32_t id, uint32_t *seed)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) {
		return true;
	}
	const uint32_t now = __atomic_load_n(plj110_surface_seed(s), __ATOMIC_ACQUIRE);
	if (seed) {
		*seed = now;
	}
	const bool needs = !__atomic_load_n(&s->gpuCleanValid, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&s->gpuCleanSeed, __ATOMIC_RELAXED) != now;
	s->release();
	return needs;
}
void
plj110_surface_gpu_cleaned(uint32_t id, uint32_t seed)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) {
		return;
	}
	__atomic_store_n(&s->gpuCleanSeed, seed, __ATOMIC_RELAXED);
	__atomic_store_n(&s->gpuCleanValid, true, __ATOMIC_RELEASE);
	s->release();
}
void
plj110_surface_gpu_wrote(uint32_t id)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) {
		return;
	}
	__atomic_store_n(&s->gpuDirty, true, __ATOMIC_RELEASE);
	s->release();
}
/* Kernel CPU wrote the pixels (scaler transform): bump the seed so the next
 * GPU import cleans instead of reusing a stale shadow, and drop any pending
 * GPU-dirty acquire (the CPU copy is now the newest). */
void
plj110_surface_cpu_wrote(PLJ110Surface *s)
{
	if (s == NULL) {
		return;
	}
	OSIncrementAtomic((volatile SInt32 *)plj110_surface_seed(s));
	__atomic_store_n(&s->gpuDirty, false, __ATOMIC_RELEASE);
}
static void
plj110_surface_seq_max(uint64_t *slot, uint64_t seq)
{
	uint64_t old = __atomic_load_n(slot, __ATOMIC_RELAXED);
	while (old < seq &&
	    !__atomic_compare_exchange_n(slot, &old, seq, false,
	    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
	}
}
void
plj110_surface_gpu_queued(uint32_t id, uint64_t seq)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) return;
	plj110_surface_seq_max(&s->gpuQueuedSeq, seq);
	s->release();
}
void
plj110_surface_gpu_completed(uint32_t id, uint64_t seq)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) return;
	plj110_surface_seq_max(&s->gpuCompletedSeq, seq);
	s->release();
}
void
plj110_surface_gpu_failed(uint32_t id, uint64_t seq)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) return;
	plj110_surface_seq_max(&s->gpuFailedSeq, seq);
	s->release();
}
uint64_t
plj110_surface_gpu_queued_seq(uint32_t id)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) return 0;
	uint64_t seq = __atomic_load_n(&s->gpuQueuedSeq, __ATOMIC_ACQUIRE);
	s->release();
	return seq;
}
uint64_t
plj110_surface_gpu_completed_seq(uint32_t id)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) return 0;
	uint64_t seq = __atomic_load_n(&s->gpuCompletedSeq, __ATOMIC_ACQUIRE);
	s->release();
	return seq;
}
uint64_t
plj110_surface_gpu_failed_seq(uint32_t id)
{
	PLJ110Surface *s = plj110_surface_copy(id);
	if (s == NULL) return 0;
	uint64_t seq = __atomic_load_n(&s->gpuFailedSeq, __ATOMIC_ACQUIRE);
	s->release();
	return seq;
}
bool
plj110_surface_cpu_acquire_claim(PLJ110Surface *s, uintptr_t *va, uint64_t *length)
{
	if (s == NULL || !__atomic_load_n(&s->gpuDirty, __ATOMIC_ACQUIRE)) {
		return false;
	}
	const uintptr_t addr = s->kernelAddress();
	const uint64_t len = s->memory != NULL ? s->memory->getLength() : 0;
	if (addr == 0 || len == 0) {
		return false;
	}
	/* Failed mapping must leave the acquire pending. An exchange consumes
	 * only the observed write; a subsequent producer can set it again. The
	 * caller still owes the IOSurface CPU/GPU ownership protocol. */
	if (!__atomic_exchange_n(&s->gpuDirty, false, __ATOMIC_ACQ_REL)) {
		return false;
	}
	*va = addr;
	*length = len;
	return true;
}

void
plj110_surface_cpu_invalidate_range(uintptr_t va, uint64_t length)
{
	if (va == 0 || length == 0) {
		return;
	}
	/* Clean+invalidate (PIPT: every alias): drops the CPU's stale copies of
	 * lines the GPU wrote, including speculative fills since the job. */
	uint64_t ctr;
	__asm__ volatile ("mrs %0, ctr_el0" : "=r"(ctr));
	const uint64_t line = 4ULL << ((ctr >> 16) & 15);
	__asm__ volatile ("dsb sy" ::: "memory");
	for (uintptr_t a = va & ~(line - 1); a < va + length; a += line) {
		__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

void
plj110_surface_cpu_acquire(PLJ110Surface *s)
{
	uintptr_t va = 0;
	uint64_t length = 0;
	if (plj110_surface_cpu_acquire_claim(s, &va, &length)) {
		plj110_surface_cpu_invalidate_range(va, length);
	}
}

/*
 * Give the surface an id and a table slot; the table holds one retain and a
 * user count (creators, client mappings, kernel holders). Lock held.
 */
static bool
plj110_surface_insert_locked(PLJ110Surface *s)
{
	for (uint32_t n = 0; n < PLJ110_SURFACE_MAX_ID - 1; n++) {
		uint32_t id = plj110_surface_next_id;
		plj110_surface_next_id = id + 1 < PLJ110_SURFACE_MAX_ID ? id + 1 : 1;
		if (plj110_surface_table[id] == NULL) {
			s->id = id;
			if (s->creator[0] == 0) {
				proc_selfname(s->creator, sizeof(s->creator));
			}
			s->retain();
			plj110_surface_table[id] = s;
			plj110_surface_users[id] = 1;
			*(uint64_t *)s->state->getBytesNoCopy() = id;   /* registry id */
			return true;
		}
	}
	return false;
}

/*
 * 244: 243 had 517 IOSurface creates fail with kIOReturnNoMemory, down to a
 * 4x4 (16 KiB) surface, i.e. the 1536 MiB wired budget was used up. Nothing
 * said who held it. When the budget check refuses (first 4, then every 64th),
 * sum the table: live wired buffers, the part marked purgeable-volatile (real
 * IOSurface reclaims those; we only record the state), bytes alive but no
 * longer in the table (held by mappings/GPU imports only), and the top
 * creators. Observation only; no purge, no limit change.
 */
static uint32_t plj110_surface_refused;     /* budget refusals since boot */
static uint32_t plj110_surface_zombie_drops; /* diag26: zombie views that let their surface go */

/*
 * diag26: every 30 s (checked on create) say how the wired budget is spent,
 * so a leak outside the table is visible before anything is refused.
 */
static void
plj110_surface_periodic(void)
{
	static uint64_t next;
	uint64_t now = mach_absolute_time(), ns;
	absolutetime_to_nanoseconds(now, &ns);
	if (ns < next || plj110_surface_lock == NULL) {
		return;
	}
	next = ns + 30ull * NSEC_PER_SEC;
	uint64_t table = 0;
	uint32_t live = 0;
	IOLockLock(plj110_surface_lock);
	for (uint32_t id = 1; id < PLJ110_SURFACE_MAX_ID; id++) {
		PLJ110Surface *t = plj110_surface_table[id];
		if (t != NULL && OSDynamicCast(IOBufferMemoryDescriptor, t->memory) != NULL) {
			live++;
			table += t->allocSize;
		}
	}
	IOLockUnlock(plj110_surface_lock);
	uint64_t wired = plj110_surface_wired;
	IOLog("PLJ110 SURF WIRED: up %llu s wired %llu MiB of %llu; table %u surfaces %llu MiB; outside table %lld MiB; refused %u; zombie drops %u\n",
	    ns / NSEC_PER_SEC, wired >> 20, PLJ110_SURFACE_WIRED_MAX >> 20, live, table >> 20,
	    ((long long)wired - (long long)table) / (1 << 20), plj110_surface_refused, plj110_surface_zombie_drops);
}

static void
plj110_surface_budget_audit(uint32_t want)
{
	uint32_t n = ++plj110_surface_refused;
	if (n > 4 && n % 64) {
		return;
	}
	struct { char name[17]; uint64_t bytes; uint32_t count; } top[12];
	bzero(top, sizeof(top));
	uint64_t table = 0, vol = 0, empty = 0;
	uint32_t live = 0, other = 0;
	IOLockLock(plj110_surface_lock);
	for (uint32_t id = 1; id < PLJ110_SURFACE_MAX_ID; id++) {
		PLJ110Surface *s = plj110_surface_table[id];
		if (s == NULL || OSDynamicCast(IOBufferMemoryDescriptor, s->memory) == NULL) {
			continue;
		}
		live++;
		table += s->allocSize;
		if (s->purgeable == 1) {
			vol += s->allocSize;
		} else if (s->purgeable == 2) {
			empty += s->allocSize;
		}
		unsigned k;
		for (k = 0; k < 12 && top[k].bytes && strncmp(top[k].name, s->creator, sizeof(top[k].name)); k++) {
		}
		if (k < 12) {
			if (!top[k].bytes) {
				strlcpy(top[k].name, s->creator[0] ? s->creator : "?", sizeof(top[k].name));
			}
			top[k].bytes += s->allocSize;
			top[k].count++;
		} else {
			other++;
		}
	}
	IOLockUnlock(plj110_surface_lock);
	uint64_t wired = plj110_surface_wired;
	IOLog("PLJ110 SURF BUDGET: refused #%u want %u wired %llu MiB of %llu; table %u surfaces %llu MiB (volatile %llu MiB, empty %llu MiB); outside table %lld MiB\n",
	    n, want, wired >> 20, PLJ110_SURFACE_WIRED_MAX >> 20, live, table >> 20, vol >> 20, empty >> 20,
	    ((long long)wired - (long long)table) / (1 << 20));
	for (unsigned k = 0; k < 12 && top[k].bytes; k++) {
		IOLog("PLJ110 SURF BUDGET:   %s %u surfaces %llu MiB\n", top[k].name, top[k].count, top[k].bytes >> 20);
	}
	if (other) {
		IOLog("PLJ110 SURF BUDGET:   (%u surfaces from more creators)\n", other);
	}
}

/* Add a user to a surface that may have left the table (port lookups). */
static bool
plj110_surface_get(PLJ110Surface *s)
{
	bool ok = true;
	IOLockLock(plj110_surface_lock);
	if (plj110_surface_table[s->id] == s) {
		plj110_surface_users[s->id]++;
	} else if (plj110_surface_table[s->id] == NULL) {
		s->retain();
		plj110_surface_table[s->id] = s;
		plj110_surface_users[s->id] = 1;
	} else {
		ok = false;
	}
	IOLockUnlock(plj110_surface_lock);
	return ok;
}

/* Drop a user; the last one removes the surface from the table. */
static void
plj110_surface_put(PLJ110Surface *s)
{
	bool drop = false;
	IOLockLock(plj110_surface_lock);
	if (plj110_surface_table[s->id] == s && --plj110_surface_users[s->id] == 0) {
		plj110_surface_table[s->id] = NULL;
		drop = true;
	}
	IOLockUnlock(plj110_surface_lock);
	if (drop) {
		s->release();
	}
}

PLJ110Surface *
plj110_surface_copy(uint32_t id)
{
	PLJ110Surface *s = NULL;
	if (id == 0 || id >= PLJ110_SURFACE_MAX_ID || plj110_surface_lock == NULL) {
		return NULL;
	}
	IOLockLock(plj110_surface_lock);
	s = plj110_surface_table[id];
	if (s != NULL) {
		s->retain();
	}
	IOLockUnlock(plj110_surface_lock);
	return s;
}

/* The table lock; the framebuffer may publish a surface before the root starts. */
static void
plj110_surface_init_lock(void)
{
	if (plj110_surface_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &plj110_surface_lock)) {
			IOLockFree(lock);
		}
	}
}

static PLJ110Surface *
plj110_surface_alloc(void)
{
	plj110_surface_init_lock();
	PLJ110Surface *s = OSTypeAlloc(PLJ110Surface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
	if (s->state == NULL) {
		s->release();
		return NULL;
	}
	bzero(s->state->getBytesNoCopy(), page_size);
	return s;
}

static bool
plj110_surface_publish(PLJ110Surface *s)
{
	bool ok;
	IOLockLock(plj110_surface_lock);
	ok = plj110_surface_insert_locked(s);
	IOLockUnlock(plj110_surface_lock);
	return ok;
}

PLJ110Surface *
plj110_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	PLJ110Surface *s = plj110_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)round_page(bytesPerRow * height);
	s->memory = IOMemoryDescriptor::withPhysicalAddress(phys, s->allocSize, kIODirectionInOut);
	s->mapCache = kIOMapWriteCombineCache;
	if (s->memory == NULL || !plj110_surface_publish(s)) {
		s->release();
		return NULL;
	}
	return s;
}

PLJ110Surface *
plj110_surface_create_buffer(uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	if (!width || !height || width > UINT32_MAX / 4 || bytesPerRow < width * 4)
		return NULL;
	uint64_t used = (uint64_t)bytesPerRow * height;
	if (!used || used > (128ULL << 20) - page_size)
		return NULL;
	PLJ110Surface *s = plj110_surface_alloc();
	if (!s) return NULL;
	s->width = width; s->height = height; s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4; s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat; s->allocSize = (uint32_t)round_page(used);
	IOBufferMemoryDescriptor *memory = NULL;
	if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&plj110_surface_wired) +
	    s->allocSize <= PLJ110_SURFACE_WIRED_MAX) {
		memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
	} else {
		plj110_surface_budget_audit(s->allocSize);
	}
	if (!memory) {
		OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&plj110_surface_wired);
		s->release(); return NULL;
	}
	s->memory = memory; s->mapCache = kIOMapDefaultCache;
	if (!memory->getBytesNoCopy()) { s->release(); return NULL; }
	bzero(memory->getBytesNoCopy(), s->allocSize);
	if (!plj110_surface_publish(s)) { s->release(); return NULL; }
	return s;
}

mach_port_name_t
plj110_surface_port_in_task(PLJ110Surface *s, task_t task)
{
	mach_port_name_t name = 0;
	IOUserClient::copyPortNameForObjectInTask(task, s, &name);
	return name;
}

static uint32_t
plj110_dict_u32(OSDictionary *dict, const char *key, uint32_t def)
{
	OSNumber *n = OSDynamicCast(OSNumber, dict->getObject(key));
	return n != NULL ? n->unsigned32BitValue() : def;
}

static IOReturn plj110_surface_use_task_memory(PLJ110Surface *s, task_t task, uint64_t address, uint64_t size);

/* dali0199: explicit zero requests a kernel-selected default size. */
static uint32_t
plj110_dict_u32_nz(OSDictionary *dict,const char *key,uint32_t def)
{
 uint32_t value=plj110_dict_u32(dict,key,0);return value?value:def;
}

static uint32_t
plj110_div_up(uint32_t a, uint32_t b)
{
	return b > 1 ? (a + b - 1) / b : a;
}

static uint32_t
plj110_row_bytes(uint32_t width, uint32_t ew, uint32_t bpe)
{
	uint64_t row = (uint64_t)plj110_div_up(width, ew) * bpe;
	return (uint32_t)((row + PLJ110_SURFACE_ROW_ALIGN - 1) & ~(uint64_t)(PLJ110_SURFACE_ROW_ALIGN - 1));
}

/* Geometry from the creation properties (IOSurface.h keys). */
static IOReturn
plj110_surface_layout(PLJ110Surface *s, OSDictionary *props)
{
	uint64_t end;

	s->width = plj110_dict_u32(props, "IOSurfaceWidth", 0);
	s->height = plj110_dict_u32(props, "IOSurfaceHeight", 0);
	s->bytesPerElement = (uint16_t)plj110_dict_u32(props, "IOSurfaceBytesPerElement", 4);
	s->elementWidth = (uint8_t)plj110_dict_u32(props, "IOSurfaceElementWidth", 1);
	s->elementHeight = (uint8_t)plj110_dict_u32(props, "IOSurfaceElementHeight", 1);
	s->pixelFormat = plj110_dict_u32(props, "IOSurfacePixelFormat", 0);
	s->cacheMode = plj110_dict_u32(props, "IOSurfaceCacheMode", 0);
	s->offset = plj110_dict_u32(props, "IOSurfaceOffset", 0);
	if (s->width > PLJ110_SURFACE_MAX_DIM || s->height > PLJ110_SURFACE_MAX_DIM ||
	    s->bytesPerElement > 64 || s->elementWidth == 0 || s->elementHeight == 0) {
		return kIOReturnBadArgument;
	}
	s->bytesPerRow = plj110_dict_u32_nz(props, "IOSurfaceBytesPerRow",
	    plj110_row_bytes(s->width, s->elementWidth, s->bytesPerElement));
	if (s->bytesPerRow < (uint64_t)plj110_div_up(s->width, s->elementWidth) * s->bytesPerElement) {
		return kIOReturnBadArgument;
	}
	end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * plj110_div_up(s->height, s->elementHeight);

	OSArray *planes = OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	s->planeCount = 0;
	if (planes != NULL) {
		uint64_t next = s->offset;
		if (planes->getCount() > PLJ110_SURFACE_MAX_PLANES) {
			return kIOReturnBadArgument;
		}
		for (unsigned int i = 0; i < planes->getCount(); i++) {
			OSDictionary *pd = OSDynamicCast(OSDictionary, planes->getObject(i));
			struct plj110_surface_plane *p = &s->planes[i];
			if (pd == NULL) {
				return kIOReturnBadArgument;
			}
			p->width = plj110_dict_u32(pd, "IOSurfacePlaneWidth", s->width);
			p->height = plj110_dict_u32(pd, "IOSurfacePlaneHeight", s->height);
			p->bytesPerElement = (uint16_t)plj110_dict_u32(pd, "IOSurfacePlaneBytesPerElement", 1);
			p->elementWidth = (uint8_t)plj110_dict_u32(pd, "IOSurfacePlaneElementWidth", 1);
			p->elementHeight = (uint8_t)plj110_dict_u32(pd, "IOSurfacePlaneElementHeight", 1);
			if (p->width > PLJ110_SURFACE_MAX_DIM || p->height > PLJ110_SURFACE_MAX_DIM ||
			    p->bytesPerElement > 64 || p->elementWidth == 0 || p->elementHeight == 0) {
				return kIOReturnBadArgument;
			}
			p->bytesPerRow = plj110_dict_u32_nz(pd, "IOSurfacePlaneBytesPerRow",
			    plj110_row_bytes(p->width, p->elementWidth, p->bytesPerElement));
			p->offset = plj110_dict_u32(pd, "IOSurfacePlaneOffset", (uint32_t)next);
			uint64_t minimum_row=(uint64_t)plj110_div_up(p->width,p->elementWidth)*p->bytesPerElement;
			uint64_t plane_size=(uint64_t)p->bytesPerRow*plj110_div_up(p->height,p->elementHeight);
			if(p->bytesPerRow<minimum_row||plane_size>UINT32_MAX)return kIOReturnBadArgument;
			p->size = plj110_dict_u32_nz(pd, "IOSurfacePlaneSize",(uint32_t)plane_size);
			if(p->size<plane_size)return kIOReturnBadArgument;
			next = round_page((uint64_t)p->offset + p->size);
			if ((uint64_t)p->offset + p->size > end) {
				end = (uint64_t)p->offset + p->size;
			}
		}
		s->planeCount = planes->getCount();
	}

	uint64_t alloc = plj110_dict_u32(props, "IOSurfaceAllocSize", 0);
	if (alloc < end) {
		alloc = end;
	}
	alloc = round_page(alloc);
	if (alloc == 0 || alloc > PLJ110_SURFACE_MAX_ALLOC) {
		return kIOReturnNoMemory;
	}
	s->allocSize = (uint32_t)alloc;
	return kIOReturnSuccess;
}

#include "PLJ110SharedEventCounter.inc"

/* Per-client mapping of one surface. */
class PLJ110SurfaceRef : public OSObject {
	OSDeclareDefaultStructors(PLJ110SurfaceRef);

public:
	PLJ110Surface *surface;
	IOMemoryMap  *data;
	IOMemoryMap  *state;
	uint32_t      count;
	bool          detached;     /* trap 4 seen: the framework is releasing this view */
	bool          released;     /* released: only its state page stays mapped (fZombies) */

	bool init() APPLE_KEXT_OVERRIDE { detached = false; released = false; return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(PLJ110SurfaceRef, OSObject);

void
PLJ110SurfaceRef::free()
{
	plj110_surface_map_remove(data);
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(state);
	if (surface != NULL) {
		if (!released) {
			plj110_surface_put(surface);
		}
		surface->release();
		surface = NULL;
	}
	OSObject::free();
}

class IOCoreSurfaceRoot : public IOService {
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	plj110_surface_init_lock();
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	registerService();
	IOLog("PLJ110 SURF: IOCoreSurfaceRoot registered\n");
	return true;
}

/* Retained registration: callback/refcon are opaque, never invoked in kernel. */
class PLJ110EventListener : public OSObject {
	OSDeclareDefaultStructors(PLJ110EventListener);
public:
	OSAsyncReference64 ref;
	IOLock *sendLock;
	bool ownsRight;
	bool canceled = false; /* protected by sendLock */
	io_user_reference_t key;
	bool initReference(IOExternalMethodArguments *args);
	void free() APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PLJ110EventListener, OSObject);

class PLJ110EventViewOwner;
class PLJ110EventRight;

class IOSurfaceRootUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fRefs;
	OSArray *fZombies;      /* released views whose state page is still mapped, oldest first */
	PLJ110EventListener *fEventListeners[64]; /* protected by fLock */
	bool fEventListenersClosed;
	PLJ110EventViewOwner *fEventViews = NULL;
	IOReturn eventCapabilityCreate(uint64_t *out);
	PLJ110SharedEventCounter *eventCapabilityCopy(uint64_t name);
	IOReturn eventCapabilityImport(uint64_t name, uint64_t *out);
	IOReturn eventExternalMethod(uint32_t selector, IOExternalMethodArguments *args);
	void eventMapsClose();

	PLJ110SurfaceRef *findRef(uint32_t id, unsigned int *index, bool detached = false);
	IOReturn addRef(PLJ110Surface *s, PLJ110SurfaceRef **refOut, bool *existing);
	IOReturn returnSurface(PLJ110Surface *s, IOExternalMethodArguments *args);
	IOReturn create(IOExternalMethodArguments *args);
	IOReturn wrapClient(uint32_t selector, IOExternalMethodArguments *args);
	IOReturn valueCall(uint32_t selector, IOExternalMethodArguments *args);
	IOReturn bulkAttachments(IOExternalMethodArguments *args);

public:
	/* Event service is gated by the experimental boot argument. */
	IOReturn eventListenerAdd(IOExternalMethodArguments *args);
	IOReturn eventListenerRemove(io_user_reference_t key);
	PLJ110EventListener *eventListenerCopy(io_user_reference_t key);
	static IOReturn eventListenerDeliver(PLJ110EventListener *listener,
	    io_user_reference_t block, io_user_reference_t event, uint64_t value);
	void eventListenersClose();
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;

	IOReturn trapUseCount(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapLock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapUnlock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapRelease(void *id, void *, void *, void *, void *, void *);
	IOReturn trapDetach(void *id, void *, void *, void *, void *, void *);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

static void plj110_event_cancel_listener(PLJ110EventListener *);
#include "PLJ110SurfaceEventListeners.inc"
#include "PLJ110SharedEventPending.inc"
#include "PLJ110SurfaceEventViews.inc"
#include "PLJ110SurfaceEventCapability.inc"

static uint64_t plj110_surf_logged;      /* selectors / traps already logged (< 64) */

static void
plj110_surf_log_once(const char *what, uint32_t n)
{
	uint32_t bit = (what[0] == 't' ? 48 : 0) + n;
	if (bit >= 64 || (plj110_surf_logged & (1ULL << bit))) {
		return;
	}
	plj110_surf_logged |= 1ULL << bit;
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("PLJ110 SURF: %s %s %u\n", name, what, n);
}

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	bzero(fEventListeners, sizeof(fEventListeners));
	fEventListenersClosed = false;
	fEventViews = PLJ110EventViewOwner::make();
	fLock = IOLockAlloc();
	fRefs = OSArray::withCapacity(16);
	fZombies = OSArray::withCapacity(16);
	return fLock != NULL && fRefs != NULL;
}

void
IOSurfaceRootUserClient::free()
{
	if (fLock != NULL) {
		eventListenersClose();
		eventMapsClose();
	}
	OSSafeReleaseNULL(fEventViews);
	OSSafeReleaseNULL(fRefs);
	OSSafeReleaseNULL(fZombies);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	eventListenersClose();
	eventMapsClose();
	IOLockLock(fLock);
	fRefs->flushCollection();
	if (fZombies != NULL) {
		fZombies->flushCollection();
	}
	IOLockUnlock(fLock);
	terminate();
	return kIOReturnSuccess;
}

/* Lock held. */
PLJ110SurfaceRef *
IOSurfaceRootUserClient::findRef(uint32_t id, unsigned int *index, bool detached)
{
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		PLJ110SurfaceRef *ref = (PLJ110SurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id == id && ref->detached == detached) {
			if (index != NULL) {
				*index = i;
			}
			return ref;
		}
	}
	return NULL;
}

/*
 * Count one more create/lookup of s by this client, mapping it into the
 * task the first time. Takes over the caller's user count on s.
 *
 * A lookup of a surface this client already has maps nothing and counts
 * nothing (*existing): IOSurface.framework then gets base address -1 in the
 * lock result and reuses its cached IOSurfaceClient. Counting it instead
 * made the framework build a second client for the same id; releasing that
 * one (traps 4 + 5) unmapped the memory under the first (backboardd
 * snapshot crash in CGDataProviderCreateWithData).
 */
IOReturn
IOSurfaceRootUserClient::addRef(PLJ110Surface *s, PLJ110SurfaceRef **refOut, bool *existing)
{
	*existing = false;
	IOLockLock(fLock);
	PLJ110SurfaceRef *ref = findRef(s->id, NULL);
	if (ref != NULL && ref->surface == s) {
		IOLockUnlock(fLock);
		plj110_surface_put(s);
		*refOut = ref;
		*existing = true;
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);

	ref = OSTypeAlloc(PLJ110SurfaceRef);
	if (ref == NULL || !ref->init()) {
		OSSafeReleaseNULL(ref);
		plj110_surface_put(s);
		return kIOReturnNoMemory;
	}
	s->retain();
	ref->surface = s;
	ref->count = 1;
	ref->data = s->memory->createMappingInTask(fTask, 0, kIOMapAnywhere | s->mapCache);
	ref->state = s->state->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (ref->data == NULL || ref->state == NULL) {
		ref->release();
		return kIOReturnVMError;
	}
	IOLockLock(fLock);
	PLJ110SurfaceRef *raced = findRef(s->id, NULL);
	if (raced != NULL && raced->surface == s) {
		/* Another thread mapped it meanwhile: count there, drop ours. */
		raced->count++;
		IOLockUnlock(fLock);
		ref->release();
		*refOut = raced;
		return kIOReturnSuccess;
	}
	fRefs->setObject(ref);
	IOLockUnlock(fLock);
	plj110_surface_map_add(fTask, ref->data, s);
	ref->release();         /* fRefs holds it */
	*refOut = ref;
	return kIOReturnSuccess;
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

static void
put64(uint8_t *p, uint32_t off, uint64_t v)
{
	memcpy(p + off, &v, 8);
}

static uint64_t
plj110_surface_output_capacity(IOExternalMethodArguments *args)
{
	return args->structureOutputDescriptor != NULL ?
	    args->structureOutputDescriptor->getLength() : args->structureOutputSize;
}

/* 24A446 copies the reply to client+0x70. The ID remains at reply+0x18,
 * but geometry and plane sizes are now 64-bit. Keep reserved bytes zero. */
static void
plj110_surface_geometry_27(PLJ110Surface *s, uint8_t *out)
{
	put64(out, 0x20, s->allocSize);
	put64(out, 0x28, s->width);
	put64(out, 0x30, s->height);
	put64(out, 0x38, s->bytesPerRow);
	put64(out, 0x40, s->offset);
	put32(out, 0x48, s->pixelFormat);
	put64(out, 0x50, s->allocSize);
	put32(out, 0x58, s->planeCount);
	memcpy(out + 0x60, &s->bytesPerElement, 2);
	out[0x62] = s->elementWidth;
	out[0x63] = s->elementHeight;
	put32(out, 0x64, s->cacheMode);
	put32(out, 0x70, s->parentID);
	put32(out, 0x74, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x88 + i * 0x98;
		const struct plj110_surface_plane *pl = &s->planes[i];
		put64(p, 0x00, pl->width);
		put64(p, 0x08, pl->height);
		put64(p, 0x10, pl->bytesPerRow);
		put64(p, 0x18, pl->offset);
		put64(p, 0x20, pl->bytesPerRow);
		put64(p, 0x28, pl->size);
		memcpy(p + 0x30, &pl->bytesPerElement, 2);
		p[0x32] = pl->elementWidth;
		p[0x33] = pl->elementHeight;
	}
}

/* iOS 16 copies the result to IOSurfaceClient + 0x68. */
static void
plj110_surface_fill_result(PLJ110Surface *s, PLJ110SurfaceRef *ref, uint8_t *out, uint32_t size)
{
	bzero(out, size);
	put64(out, 0x00, ref->data->getAddress() + s->wrapDelta);
	put64(out, 0x08, ref->state->getAddress());
	put64(out, 0x10, ref->state->getAddress() + PLJ110_SURFACE_TIMESTAMPS);
	put32(out, 0x18, s->id);
	if (size == PLJ110_SURFACE_RESULT_27) {
		plj110_surface_geometry_27(s, out);
		return;
	}
	put32(out, 0x1c, s->allocSize);
	put32(out, 0x20, s->width);
	put32(out, 0x24, s->height);
	put32(out, 0x28, s->bytesPerRow);
	put32(out, 0x2c, s->offset);
	put32(out, 0x30, s->pixelFormat);
	put32(out, 0x34, s->allocSize);
	put32(out, 0x38, s->planeCount);
	memcpy(out + 0x40, &s->bytesPerElement, 2);
	out[0x42] = s->elementWidth;
	out[0x43] = s->elementHeight;
	put32(out, 0x44, s->cacheMode);
	put32(out, 0x50, s->parentID);
	put32(out, 0x54, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x68 + i * 0x80;
		const struct plj110_surface_plane *pl = &s->planes[i];
		put32(p, 0x00, pl->width);
		put32(p, 0x04, pl->height);
		put32(p, 0x08, pl->bytesPerRow); /* preserve the established slot */
		put32(p, 0x10, pl->bytesPerRow); /* dali0204 plane accessor slot */
		put32(p, 0x0c, pl->offset);
		put32(p, 0x14, pl->size);
		memcpy(p + 0x18, &pl->bytesPerElement, 2);
		p[0x1a] = pl->elementWidth;
		p[0x1b] = pl->elementHeight;
	}
}

static IOReturn
plj110_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		IOMemoryDescriptor *out = args->structureOutputDescriptor;
		IOReturn result = out->prepare();
		if (result != kIOReturnSuccess) return result;
		IOByteCount written = out->writeBytes(0, buf, len);
		IOReturn completed = out->complete();
		if (written != len) return kIOReturnUnderrun;
		if (completed != kIOReturnSuccess) return completed;
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/* Map s for this client and answer with its lock result. Takes s's user count. */
IOReturn
IOSurfaceRootUserClient::returnSurface(PLJ110Surface *s, IOExternalMethodArguments *args)
{
	PLJ110SurfaceRef *ref = NULL;
	bool existing = false;
	IOReturn ret = addRef(s, &ref, &existing);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	const uint32_t size = plj110_surface_output_capacity(args) == PLJ110_SURFACE_RESULT_27 ?
	    PLJ110_SURFACE_RESULT_27 : PLJ110_SURFACE_RESULT_SIZE;
	uint8_t *out = (uint8_t *)IOMallocZeroData(size);
	if (out == NULL) {
		ret = kIOReturnNoMemory;
	} else {
		plj110_surface_fill_result(s, ref, out, size);
		if (existing) {
			put64(out, 0x00, ~0ULL);        /* "already yours": use the cached client */
		}
		ret = plj110_struct_out(args, out, size);
		IOFreeData(out, size);
	}
	if (ret != kIOReturnSuccess && !existing) {
		/* The caller never learns the id: undo this create/lookup. */
		trapRelease((void *)(uintptr_t)s->id, NULL, NULL, NULL, NULL, NULL);
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::create(IOExternalMethodArguments *args)
{
	const char *buf = (const char *)args->structureInput;
	uint32_t len = args->structureInputSize;
	char *copy = NULL;
	IOReturn ret;

	plj110_surface_periodic();

	if (args->structureInputDescriptor != NULL) {
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len == 0 || len > PLJ110_SURFACE_MAX_PROPS) {
			return kIOReturnBadArgument;
		}
		copy = (char *)IOMallocData(len);
		if (copy == NULL) {
			return kIOReturnNoMemory;
		}
		IOMemoryDescriptor *input = args->structureInputDescriptor;
		ret = input->prepare();
		if (ret != kIOReturnSuccess) { IOFreeData(copy, len); return ret; }
		IOByteCount read = input->readBytes(0, copy, len);
		IOReturn completed = input->complete();
		if (read != len || completed != kIOReturnSuccess) {
			IOFreeData(copy, len); return read != len ? kIOReturnUnderrun : completed;
		}
		buf = copy;
	}
	OSObject *obj = (buf != NULL && len > 0) ? OSUnserializeXML(buf, len) : NULL;
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		IOLog("PLJ110 SURF: create: bad property dictionary (%u bytes)\n", len);
		return kIOReturnBadArgument;
	}

	PLJ110Surface *s = plj110_surface_alloc();
	if (s == NULL) {
		props->release();
		return kIOReturnNoMemory;
	}
	s->parentID = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
	ret = plj110_surface_layout(s, props);
	/*
	 * IOSurfaceAddress: a surface around memory the creator has already.
	 * CoreAnimation's GL renderer makes its pictures (applications' icons,
	 * layers' contents) into surfaces so; given fresh memory instead, every
	 * icon was a transparent square.
	 */
	OSNumber *client_address = OSDynamicCast(OSNumber, props->getObject("IOSurfaceAddress"));
	if (ret == kIOReturnSuccess && client_address != NULL) {
		uint64_t used = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * plj110_div_up(s->height, s->elementHeight);
		for (uint32_t i = 0; i < s->planeCount; i++) {
			if ((uint64_t)s->planes[i].offset + s->planes[i].size > used) {
				used = (uint64_t)s->planes[i].offset + s->planes[i].size;
			}
		}
		/* the memory is as big as its owner says (IOSurfaceAllocSize), not rounded up by us */
		uint64_t owned = plj110_dict_u32(props, "IOSurfaceAllocSize", 0);
		if (owned != 0) {
			used = owned;
		}
		ret = plj110_surface_use_task_memory(s, fTask, client_address->unsigned64BitValue(), used);
		/*
		 * Published here: the two branches below only run for surfaces that still need
		 * memory. Unpublished, every such surface had id 0, and the framework took them
		 * all for one surface: releasing any of them unmapped the views of the others.
		 */
		if (ret == kIOReturnSuccess && !plj110_surface_publish(s)) {
			ret = kIOReturnNoResources;
		}
		static uint32_t told;
		if (told++ < 6) {
			IOLog("PLJ110 SURF: create around client memory %#llx (%llu bytes) %ux%u fmt 0x%x -> 0x%x\n",
			    client_address->unsigned64BitValue(), used, s->width, s->height, s->pixelFormat, ret);
		}
	}
	if (ret == kIOReturnSuccess && s->memory == NULL && plj110_scanout_eligible(s)) {
		int slot = plj110_scanout_alloc_slot();
		if (slot >= 0) {
			/*
			 * Use real contiguous RAM in the controller's physical address
			 * range. EXDMA uses the address MSB register on PLJ110.
			 */
			const bool exdma = plj110_board();
			const uint64_t limit = exdma ? PLJ110_EXDMA_PHYS_LIMIT : (1ULL << 32);
			IOBufferMemoryDescriptor *cmem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
			    kIODirectionInOut | kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
			    s->allocSize, limit - PAGE_SIZE);
			IOByteCount segmentLength = 0;
			uint64_t pa = cmem != NULL ? cmem->getPhysicalSegment(0, &segmentLength, kIOMemoryMapperNone) : 0;
			if (cmem != NULL && (!pa || pa >= limit || segmentLength < s->allocSize || s->allocSize > limit - pa)) {
				cmem->release();
				cmem = NULL;
			}
			if (cmem != NULL) {
				OSAddAtomic64(s->allocSize, (volatile SInt64 *)&plj110_surface_wired);
			}
			s->memory = cmem;
			if (s->memory != NULL) {
				s->scanoutPhys = pa;
				s->scanoutSlot = slot;
				s->mapCache = kIOMapDefaultCache;
				uintptr_t va = s->kernelAddress();
				if (va != 0) {
					bzero((void *)va, s->allocSize);
				}
				if (!plj110_surface_publish(s)) {
					ret = kIOReturnNoResources;
				}
			} else {
				plj110_scanout_free_slot(slot);
			}
			static uint32_t scanout_told;
			if (scanout_told++ < 8) {
				IOLog("PLJ110 SURF: scanout-eligible %ux%u alloc %u -> pa %llx slot %d;zero-copy present %s\n",
				    s->width, s->height, s->allocSize, s->scanoutPhys, s->scanoutSlot,
				    s->scanoutPhys ? "possible" : "unavailable, copy fallback");
			}
		}
	}
	if (ret == kIOReturnSuccess && s->memory == NULL) {
		IOBufferMemoryDescriptor *mem = NULL;
		if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&plj110_surface_wired) +
		    s->allocSize <= PLJ110_SURFACE_WIRED_MAX) {
			mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
			    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
		} else {
			plj110_surface_budget_audit(s->allocSize);
		}
		if (mem == NULL) {
			OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&plj110_surface_wired);
			ret = kIOReturnNoMemory;
		} else {
			bzero(mem->getBytesNoCopy(), s->allocSize);
			s->memory = mem;
			s->mapCache = kIOMapDefaultCache;
			if (!plj110_surface_publish(s)) {
				ret = kIOReturnNoResources;
			}
		}
	}
	if (ret != kIOReturnSuccess || plj110_surface_creates_logged < 64) {
		char name[32];
		proc_selfname(name, sizeof(name));
		plj110_surface_creates_logged++;
		IOLog("PLJ110 SURF: %s create id %u %ux%u fmt 0x%x bpe %u bpr %u planes %u size %u keys %u -> 0x%x\n",
		    name, s->id, s->width, s->height, s->pixelFormat, s->bytesPerElement,
		    s->bytesPerRow, s->planeCount, s->allocSize, props->getCount(), ret);
	}
	props->release();
	if (ret != kIOReturnSuccess) {
		s->release();
		return ret;
	}
	ret = returnSurface(s, args);   /* takes the creator's user count */
	s->release();
	return ret;
}

/*
 * Make s's pixels the memory a task has already at address (size bytes): the
 * range is prepared (wired) for as long as the surface lives, and every task
 * that looks the surface up maps those same pages.
 */
static IOReturn
plj110_surface_use_task_memory(PLJ110Surface *s, task_t task, uint64_t address, uint64_t size)
{
	if (address == 0 || size == 0 || size > PLJ110_SURFACE_MAX_ALLOC) {
		return kIOReturnBadArgument;
	}
	uint64_t first = trunc_page_64(address);
	uint64_t length = round_page_64(address + size) - first;
	IOMemoryDescriptor *md = NULL;
	IOReturn held = kIOReturnNoMemory;
	/* writable if it can be; a picture that is only shown may be read-only memory */
	for (int attempt = 0; attempt < 2 && held != kIOReturnSuccess; attempt++) {
		OSSafeReleaseNULL(md);
		md = IOMemoryDescriptor::withAddressRange(first, length, attempt == 0 ? kIODirectionInOut : kIODirectionOut, task);
		held = md != NULL ? md->prepare() : kIOReturnNoMemory;
	}
	if (held != kIOReturnSuccess) {
		OSSafeReleaseNULL(md);
		return kIOReturnVMError;
	}
	s->memory = md;
	s->wrapped = true;
	s->wrapDelta = (uint32_t)(address - first);
	s->mapCache = kIOMapDefaultCache;
	return kIOReturnSuccess;
}

/* The structure input of a call, wherever it came (inline or a descriptor), copied. Free with IOFreeData. */
static uint8_t *
plj110_struct_in(IOExternalMethodArguments *args, uint32_t *len)
{
	uint8_t *copy;

	if (args->structureInputDescriptor != NULL) {
		*len = (uint32_t)args->structureInputDescriptor->getLength();
	} else {
		*len = args->structureInputSize;
	}
	if (*len == 0 || *len > PLJ110_SURFACE_MAX_PROPS || (copy = (uint8_t *)IOMallocData(*len)) == NULL) {
		return NULL;
	}
	if (args->structureInputDescriptor != NULL) {
		IOMemoryDescriptor *input = args->structureInputDescriptor;
		if (input->prepare() != kIOReturnSuccess) { IOFreeData(copy, *len); return NULL; }
		IOByteCount read = input->readBytes(0, copy, *len);
		IOReturn completed = input->complete();
		if (read != *len || completed != kIOReturnSuccess) { IOFreeData(copy, *len); return NULL; }
	} else {
		if (args->structureInput == NULL) { IOFreeData(copy, *len); return NULL; }
		memcpy(copy, args->structureInput, *len);
	}
	return copy;
}

static uint32_t *
plj110_state32(PLJ110Surface *s, uint32_t offset)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + offset);
}

/* After a change of the values: a new (odd) seed and the room a fetch of all of them needs. Lock held. */
static void
plj110_values_changed(PLJ110Surface *s)
{
	uint32_t size = 0;

	if (s->values != NULL && s->values->getCount() != 0) {
		OSSerialize *ser = OSSerialize::binaryWithCapacity(4096);
		if (ser != NULL && s->values->serialize(ser)) {
			size = ser->getLength() + 8;
		}
		OSSafeReleaseNULL(ser);
	}
	*plj110_state32(s, PLJ110_SURFACE_STATE_VSEED) = (*plj110_state32(s, PLJ110_SURFACE_STATE_VSEED) + 2) | 1;
	*plj110_state32(s, PLJ110_SURFACE_STATE_VSIZE) = size;
}

static IOReturn
plj110_reply_seed(IOExternalMethodArguments *args, uint32_t seed)
{
	if (args->structureOutput != NULL && args->structureOutputSize >= sizeof(seed)) {
		memcpy(args->structureOutput, &seed, sizeof(seed));
		args->structureOutputSize = sizeof(seed);
	}
	return kIOReturnSuccess;
}

/*
 * Values. Requests start with the surface id (8 bytes). SetValue: then a
 * serialized array, [value, key] or [dictionary of them all]. RemoveValue and
 * CopyValue: then a key, NUL-terminated (empty: all). Changes answer the new
 * seed; CopyValue answers 4 unused bytes, the seed, the serialized value.
 */
IOReturn
IOSurfaceRootUserClient::valueCall(uint32_t selector, IOExternalMethodArguments *args)
{
	uint32_t len = 0, id, seed = 0;
	uint8_t *in = plj110_struct_in(args, &len);
	IOReturn ret = kIOReturnBadArgument;
	PLJ110Surface *s;
	OSSerialize *ser = NULL;
	uint32_t length = 0;

	if (in == NULL) {
		return kIOReturnBadArgument;
	}
	if (len < 9 || (selector != kPLJ110SurfaceSetValue && in[len - 1] != 0)) {
		IOFreeData(in, len);
		return kIOReturnBadArgument;
	}
	memcpy(&id, in, sizeof(id));
	s = plj110_surface_copy(id);
	if (s == NULL) {
		IOFreeData(in, len);
		return kIOReturnNotFound;
	}
	OSObject *obj = selector == kPLJ110SurfaceSetValue ? OSUnserializeXML((const char *)in + 8, len - 8) : NULL;
	IOLockLock(plj110_surface_lock);
	if (s->values == NULL) {
		s->values = OSDictionary::withCapacity(4);
	}
	if (s->values == NULL) {
		ret = kIOReturnNoMemory;
	} else if (selector == kPLJ110SurfaceSetValue) {
		OSArray *array = OSDynamicCast(OSArray, obj);
		OSString *key = array != NULL ? OSDynamicCast(OSString, array->getObject(1)) : NULL;
		OSDictionary *all = array != NULL ? OSDynamicCast(OSDictionary, array->getObject(0)) : NULL;
		if (array != NULL && array->getCount() == 2 && key != NULL && array->getObject(0) != NULL) {
			s->values->setObject(key, array->getObject(0));
			ret = kIOReturnSuccess;
		} else if (array != NULL && array->getCount() == 1 && all != NULL) {
			s->values->merge(all);
			ret = kIOReturnSuccess;
		}
		if (ret == kIOReturnSuccess) {
			plj110_values_changed(s);
		}
	} else if (selector == kPLJ110SurfaceRemoveValue) {
		const char *key = (const char *)in + 8;
		if (key[0] == 0) {
			s->values->flushCollection();
		} else {
			s->values->removeObject(key);
		}
		plj110_values_changed(s);
		ret = kIOReturnSuccess;
	} else {
		const char *key = (const char *)in + 8;
		OSObject *value = key[0] != 0 ? s->values->getObject(key) : s->values;
		ret = kIOReturnSuccess;
		if (value != NULL && (key[0] != 0 || s->values->getCount() != 0)) {
			ser = OSSerialize::binaryWithCapacity(4096);
			if (ser == NULL || !value->serialize(ser)) {
				ret = kIOReturnNoMemory;
			} else {
				length = ser->getLength();
			}
		}
	}
	seed = *plj110_state32(s, PLJ110_SURFACE_STATE_VSEED);
	IOLockUnlock(plj110_surface_lock);
	OSSafeReleaseNULL(obj);
	IOFreeData(in, len);

	if (ret == kIOReturnSuccess && selector == kPLJ110SurfaceCopyValue) {
		uint32_t header[2] = { 0, seed }, total = (uint32_t)sizeof(header) + length;
		if (args->structureOutputDescriptor != NULL) {
			IOMemoryDescriptor *out = args->structureOutputDescriptor;
			if (out->getLength() < total) {
				ret = kIOReturnNoSpace;
			} else if ((ret = out->prepare()) == kIOReturnSuccess) {
				IOByteCount written = out->writeBytes(0, header, sizeof(header));
				if (written == sizeof(header) && length != 0) {
					written += out->writeBytes(sizeof(header), ser->text(), length);
				}
				IOReturn completed = out->complete();
				if (written != total) ret = kIOReturnUnderrun;
				else if (completed != kIOReturnSuccess) ret = completed;
				else args->structureOutputDescriptorSize = total;
			}
		} else if (args->structureOutput == NULL || args->structureOutputSize < total) {
			ret = kIOReturnNoSpace;
		} else {
			memcpy(args->structureOutput, header, sizeof(header));
			if (length != 0) {
				memcpy((uint8_t *)args->structureOutput + sizeof(header), ser->text(), length);
			}
			args->structureOutputSize = total;
		}
	} else if (ret == kIOReturnSuccess) {
		plj110_reply_seed(args, seed);
	}
	OSSafeReleaseNULL(ser);
	s->release();
	return ret;
}

/*
 * Bulk attachments (colour space, transfer function, ...): 0x70 bytes, then at
 * +0x70 their size, +0x78 a mask of the fields that changed, +0x80 the surface
 * id. The fields, by their bit, are these byte ranges of the 0x70.
 */
IOReturn
IOSurfaceRootUserClient::bulkAttachments(IOExternalMethodArguments *args)
{
	static const uint8_t field[22][2] = {
		{ 0x00, 0x20 }, { 0x20, 0x30 }, { 0x30, 0x38 }, { 0x38, 0x39 },
		{ 0x39, 0x3a }, { 0x3a, 0x3b }, { 0x3b, 0x3c }, { 0x3c, 0x3d },
		{ 0x3d, 0x3e }, { 0x3e, 0x3f }, { 0x3f, 0x40 }, { 0x40, 0x58 },
		{ 0x58, 0x5c }, { 0x5c, 0x64 }, { 0x64, 0x65 }, { 0x68, 0x70 },
		{ 0x70, 0x74 }, { 0x65, 0x66 }, { 0x66, 0x67 }, { 0x74, 0x80 },
		{ 0x80, 0x82 }, { 0x82, 0x84 },
	};
	uint32_t len = 0, id;
	uint64_t size, mask;
	uint8_t *in = plj110_struct_in(args, &len);
	PLJ110Surface *surface;

	if (in == NULL || len < 0x84) {
		if (in != NULL) {
			IOFreeData(in, len);
		}
		return kIOReturnBadArgument;
	}
	const bool ios27 = len >= 0x9c;
	const uint64_t max_bulk = ios27 ? PLJ110_SURFACE_BULK_SIZE_IOS27 : PLJ110_SURFACE_BULK_SIZE;
	const uint32_t state_off = ios27 ? PLJ110_SURFACE_STATE_BULK_IOS27 : PLJ110_SURFACE_STATE_BULK;
	const unsigned field_count = ios27 ? 22u : 15u;
	memcpy(&size, in + (ios27 ? 0x88 : 0x70), 8);
	memcpy(&mask, in + (ios27 ? 0x90 : 0x78), 8);
	memcpy(&id, in + (ios27 ? 0x98 : 0x80), 4);
	if (size > max_bulk || (surface = plj110_surface_copy(id)) == NULL) {
		IOFreeData(in, len);
		return size > max_bulk ? kIOReturnBadArgument : kIOReturnNotFound;
	}
	uint8_t *bulk = (uint8_t *)surface->state->getBytesNoCopy() + state_off;
	IOLockLock(plj110_surface_lock);
	for (unsigned idx = 0; idx < field_count; idx++) {
		if ((mask & (1ull << idx)) && field[idx][1] <= size) {
			memcpy(bulk + field[idx][0], in + field[idx][0], field[idx][1] - field[idx][0]);
		}
	}
	IOLockUnlock(plj110_surface_lock);
	IOFreeData(in, len);
	surface->release();
	return kIOReturnSuccess;
}

/*
 * IOSurfaceWrapClientImage (6: struct of 0x20 bytes: +0 address, +8 width,
 * +0xc height, +0x10 pixel format, +0x14 bytes per element, +0x18 bytes per
 * row) and IOSurfaceWrapClientMemory (7: scalars address, size): a surface
 * made of the caller's own memory (CoreAnimation's GL renderer wraps the
 * shared memory of images, icons and wallpapers so). The range is prepared
 * (wired) for as long as the surface lives; every task maps it as usual.
 */
IOReturn
IOSurfaceRootUserClient::wrapClient(uint32_t selector, IOExternalMethodArguments *args)
{
	uint64_t address, size;
	uint32_t width, height, format = 0, bpe, bpr;

	if (selector == kPLJ110SurfaceWrapClientImage) {
		const uint8_t *in = (const uint8_t *)args->structureInput;
		if (in == NULL || args->structureInputSize < 0x1c) {
			return kIOReturnBadArgument;
		}
		memcpy(&address, in, 8);
		memcpy(&width, in + 0x08, 4);
		memcpy(&height, in + 0x0c, 4);
		memcpy(&format, in + 0x10, 4);
		memcpy(&bpe, in + 0x14, 4);
		memcpy(&bpr, in + 0x18, 4);
		if (width == 0 || height == 0 || bpe == 0 || bpe > 16 || bpr < (uint64_t)width * bpe) {
			static uint32_t told;
			if (told++ < 6) {
				uint32_t w[8];
				memcpy(w, in, sizeof(w) <= args->structureInputSize ? sizeof(w) : args->structureInputSize);
				IOLog("PLJ110 SURF: wrap image refused: %08x %08x | %08x %08x %08x %08x %08x %08x (%u bytes)\n",
				    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], args->structureInputSize);
			}
			return kIOReturnBadArgument;
		}
		size = (uint64_t)bpr * height;
	} else {
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		address = args->scalarInput[0];
		size = args->scalarInput[1];
		width = (uint32_t)size;
		height = 1;
		bpe = 1;
		bpr = (uint32_t)size;
	}
	if (address == 0 || size == 0 || size > (256ull << 20)) {
		return kIOReturnBadArgument;
	}
	PLJ110Surface *s = plj110_surface_alloc();
	if (s == NULL) {
		return kIOReturnNoMemory;
	}
	IOReturn wret = plj110_surface_use_task_memory(s, fTask, address, size);
	if (wret != kIOReturnSuccess) {
		s->release();
		return wret;
	}
	s->width = width;
	s->height = height;
	s->pixelFormat = format;
	s->bytesPerElement = (uint16_t)bpe;
	s->elementWidth = 1;
	s->elementHeight = 1;
	s->bytesPerRow = bpr;
	s->allocSize = (uint32_t)size;
	s->planeCount = 0;
	if (!plj110_surface_publish(s)) {
		s->release();
		return kIOReturnNoResources;
	}
	static uint32_t logged;
	if (logged < 8) {
		logged++;
		IOLog("PLJ110 SURF: wrap %s id %u %ux%u fmt 0x%x bpe %u bpr %u size %llu at +0x%x\n",
		    selector == kPLJ110SurfaceWrapClientImage ? "image" : "memory", s->id, width, height, format, bpe, bpr,
		    size, s->wrapDelta);
	}
	IOReturn ret = returnSurface(s, args);  /* takes the creator's user count */
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	uint64_t arg0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

	/* See NOTES: the short diagnostic flag fits alongside the experimental
	 * flag in the full device command line. Never log addresses or values. */
	if ((selector >= 36 && selector <= 42) || selector == 45) {
		int diag = 0, experimental = 0;
		if (!PE_parse_boot_argn("plj110_surf_event_diag", &diag, sizeof(diag))) {
			PE_parse_boot_argn("plj110ed", &diag, sizeof(diag));
		}
		PE_parse_boot_argn("plj110_surf_events", &experimental, sizeof(experimental));
		SInt32 sample = 0;
		char name[32] = {};
		if (diag == 1) {
			static volatile SInt32 samples[2];
			proc_selfname(name, sizeof(name));
			const bool poster = strcmp(name, "AegirPoster") == 0;
			sample = OSIncrementAtomic(&samples[poster]);
			if (sample <= 0 || sample > (poster ? 48 : 16)) sample = 0;
			if (sample) {
				IOLog("PLJ110 SURF EVENT: %s pid=%d seq=%d sel=%u async=%u refs=%u in=%u out=%u structin=%u structout=%u\n",
				    name, proc_selfpid(), sample, selector, args->asyncWakePort != MACH_PORT_NULL,
				    args->asyncReferenceCount, args->scalarInputCount,
				    args->scalarOutputCount, args->structureInputSize,
				    args->structureOutputSize);
			}
		}
		if (experimental == 1) {
			const IOReturn result = eventExternalMethod(selector, args);
			if (sample) {
				IOLog("PLJ110 SURF EVENT RESULT: %s pid=%d seq=%d sel=%u kr=0x%x\n",
				    name, proc_selfpid(), sample, selector, result);
			}
			return result;
		}
	}

	switch (selector) {
	case 40:
		/* 20H392 requires async registration, without scalar or struct I/O.
		 * Match the input contract; the valid registration is still ignored
		 * until the matching listener/event lifetime is implemented. */
		if (args->asyncWakePort == MACH_PORT_NULL || args->asyncReference == NULL ||
		    args->asyncReferenceCount < 1 || args->scalarInputCount != 0 ||
		    args->scalarOutputCount != 0 || args->structureInputSize != 0 ||
		    args->structureOutputSize != 0 || args->structureInputDescriptor != NULL ||
		    args->structureOutputDescriptor != NULL) {
			return kIOReturnBadArgument;
		}
		/* On error MIG disposes the right; on success it is ours to release. */
		IOUserClient::releaseAsyncReference64(args->asyncReference);
		plj110_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	case kPLJ110SurfaceLimits: {
		const bool ios27 = plj110_surface_output_capacity(args) == 0x28;
		uint8_t limits[0x28] = { 0 };
		put32(limits, 0x0, PLJ110_SURFACE_ROW_ALIGN - 1);
		put32(limits, 0x4, PLJ110_SURFACE_ROW_ALIGN - 1);
		if (ios27) {
			put64(limits, 0x08, (uint64_t)PLJ110_SURFACE_MAX_DIM * 16);
			put64(limits, 0x10, PLJ110_SURFACE_MAX_DIM);
			put64(limits, 0x18, PLJ110_SURFACE_MAX_DIM);
			limits[0x22] = 1;
		} else {
			put32(limits, 0x08, PLJ110_SURFACE_MAX_DIM * 16);
			put32(limits, 0x0c, PLJ110_SURFACE_MAX_DIM);
			put32(limits, 0x10, PLJ110_SURFACE_MAX_DIM);
			limits[0x16] = 1;
		}
		plj110_surf_log_once("sel", selector);
		return plj110_struct_out(args, limits, ios27 ? sizeof(limits) : 0x18);
	}
	case kPLJ110SurfaceCreate:
		return create(args);
	case kPLJ110SurfaceSetValue:
	case kPLJ110SurfaceCopyValue:
	case kPLJ110SurfaceRemoveValue:
		plj110_surf_log_once("sel", selector);
		return valueCall(selector, args);
	case kPLJ110SurfaceSetBulkAttachments:
		plj110_surf_log_once("sel", selector);
		return bulkAttachments(args);
	case kPLJ110SurfaceSetPurgeable:
	case kPLJ110SurfaceBindAccel:
	case kPLJ110SurfaceSetYCbCrMatrix: {
		/* in: surface, state (out: the old one) / surface, accelerator, sub id / surface, matrix */
		PLJ110Surface *s = args->scalarInputCount >= 2 ? plj110_surface_copy((uint32_t)arg0) : NULL;
		plj110_surf_log_once("sel", selector);
		if (s == NULL) {
			return args->scalarInputCount >= 2 ? kIOReturnNotFound : kIOReturnBadArgument;
		}
		IOLockLock(plj110_surface_lock);
		if (selector == kPLJ110SurfaceSetPurgeable) {
			if (args->scalarOutputCount >= 1) {
				args->scalarOutput[0] = s->purgeable;
				args->scalarOutputCount = 1;
			}
			if (args->scalarInput[1] != 3) {        /* 3: only ask */
				s->purgeable = (uint32_t)args->scalarInput[1];
			}
		} else if (selector == kPLJ110SurfaceBindAccel && args->scalarInputCount >= 3) {
			uint16_t accel[2] = { (uint16_t)args->scalarInput[1], (uint16_t)args->scalarInput[2] };
			memcpy((uint8_t *)s->state->getBytesNoCopy() + PLJ110_SURFACE_STATE_ACCEL, accel, sizeof(accel));
		} else if (selector == kPLJ110SurfaceSetYCbCrMatrix) {
			*plj110_state32(s, PLJ110_SURFACE_STATE_YCBCR) = (uint32_t)args->scalarInput[1];
		}
		IOLockUnlock(plj110_surface_lock);
		s->release();
		return kIOReturnSuccess;
	}
	case kPLJ110SurfaceWrapClientImage:
	case kPLJ110SurfaceWrapClientMemory:
		plj110_surf_log_once("sel", selector);
		return wrapClient(selector, args);
	case kPLJ110SurfaceLookup: {
		PLJ110Surface *s = plj110_surface_copy((uint32_t)arg0);
		IOReturn ret = kIOReturnNotFound;
		if (s != NULL) {
			ret = plj110_surface_get(s) ? returnSurface(s, args) : kIOReturnNotFound;
			s->release();
		}
		plj110_surf_log_once("sel", selector);
		return ret;
	}
	case kPLJ110SurfaceLookupFromPort: {
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		PLJ110Surface *s = OSDynamicCast(PLJ110Surface, obj);
		if (ret == kIOReturnSuccess) {
			ret = (s != NULL && plj110_surface_get(s)) ? returnSurface(s, args) : kIOReturnBadArgument;
		}
		OSSafeReleaseNULL(obj);
		plj110_surf_log_once("sel", selector);
		return ret;
	}
	case kPLJ110SurfaceCreatePort: {
		PLJ110Surface *s = plj110_surface_copy((uint32_t)arg0);
		if (s == NULL || args->scalarOutputCount < 1) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		args->scalarOutput[0] = plj110_surface_port_in_task(s, fTask);
		args->scalarOutputCount = 1;
		s->release();
		plj110_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	default:
		/*
		 * A call that answers with a lock result (wrap client image 6 and
		 * memory 7, child surfaces) would hand IOSurface.framework a client
		 * made of zeroes: no shared state (CoreAnimation's GL renderer reads
		 * its EDR factor there and crashed at 0x30). Refused, the framework
		 * returns NULL and its callers take their other path.
		 */
		if ((args->structureOutputDescriptor != NULL &&
		    args->structureOutputDescriptor->getLength() >= PLJ110_SURFACE_RESULT_SIZE) ||
		    (args->structureOutput != NULL && args->structureOutputSize >= PLJ110_SURFACE_RESULT_SIZE)) {
			plj110_surf_log_once("sel (refused: lock result)", selector);
			return kIOReturnUnsupported;
		}
		/* Values, notifications, ownership, timestamps...: accept and ignore. */
		for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
			args->scalarOutput[i] = 0;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		plj110_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
}

IOReturn
IOSurfaceRootUserClient::trapUseCount(__unused void *id, __unused void *category,
    void *, void *, void *, void *)
{
	return kIOReturnSuccess;
}

static IOReturn
plj110_surface_seed_out(PLJ110Surface *s, void *seedOut, bool bump)
{
	uint32_t seed = bump ? OSIncrementAtomic((volatile SInt32 *)plj110_surface_seed(s)) + 1 :
	    *plj110_surface_seed(s);
	if (seedOut != NULL && copyout(&seed, (user_addr_t)seedOut, sizeof(seed)) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

/* Retained surface this client created or looked up, or NULL. */
static PLJ110Surface *
plj110_surface_held(IOLock *lock, OSArray *refs, uint32_t id)
{
	PLJ110Surface *s = NULL;
	IOLockLock(lock);
	for (unsigned int i = 0; i < refs->getCount(); i++) {
		PLJ110SurfaceRef *ref = (PLJ110SurfaceRef *)refs->getObject(i);
		if (ref->surface->id == id) {
			s = ref->surface;
			s->retain();
			break;
		}
	}
	IOLockUnlock(lock);
	return s;
}

IOReturn
IOSurfaceRootUserClient::trapLock(void *id, __unused void *options, void *seedOut,
    void *, void *, void *)
{
	PLJ110Surface *s = plj110_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	plj110_surface_cpu_acquire(s);   /* plj110lc: GPU writes become CPU-visible here */
	IOReturn ret = plj110_surface_seed_out(s, seedOut, false);
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	PLJ110Surface *s = plj110_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	IOReturn ret = plj110_surface_seed_out(s, seedOut,
	    !((uintptr_t)options & kIOSurfaceLockReadOnly));
	s->release();
	return ret;
}

/*
 * The framework drops a surface in two steps: trap 4 under its cache lock,
 * trap 5 after it. A lookup in between must get a view of its own (not "you
 * have it already"): trap 5 then takes the detached view away, not that one.
 * Without this, a lookup racing a release got -1 ("cached") and then lost its
 * state page under it (backboardd: IOSurfaceClientGetSeed on unmapped memory).
 */
IOReturn
IOSurfaceRootUserClient::trapDetach(void *id, void *, void *, void *, void *, void *)
{
	IOLockLock(fLock);
	PLJ110SurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, NULL);
	if (ref != NULL) {
		ref->detached = true;
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void *id, void *, void *, void *, void *, void *)
{
	unsigned int index;
	IOLockLock(fLock);
	PLJ110SurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, &index, true);
	if (ref == NULL) {
		ref = findRef((uint32_t)(uintptr_t)id, &index);
	}
	if (ref != NULL && --ref->count == 0) {
		/*
		 * The pixels are unmapped now; the state page (read-only) stays mapped a while.
		 * In backboardd another IOSurface object can still hold a framework client of
		 * the same surface after this one is released (CoreAnimation and the GL layer
		 * both keep surfaces): reading its seed from an unmapped page crashed
		 * backboardd in IOSurfaceClientGetSeed. The last 256 released views keep
		 * their page (16 KB each), the oldest goes first.
		 */
		plj110_surface_map_remove(ref->data);
		OSSafeReleaseNULL(ref->data);
		plj110_surface_put(ref->surface);
		/*
		 * diag26: the zombie keeps only its state page mapping (the map holds
		 * the state descriptor). Holding the surface too kept every released
		 * surface's pixels wired: ~1.46 GiB outside the table by uptime 30 s,
		 * after which all creates (camera preview pool included) failed.
		 * Only fRefs is searched by id; zombies are never looked at again.
		 */
		ref->surface->release();
		ref->surface = NULL;
		plj110_surface_zombie_drops++;
		ref->released = true;
		ref->detached = false;
		if (fZombies != NULL && fZombies->setObject(ref)) {
			if (fZombies->getCount() > 256) {
				fZombies->removeObject(0);
			}
		}
		fRefs->removeObject(index);
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

static IOExternalTrap plj110_surface_traps[] = {
	[kPLJ110SurfaceTrapIncrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[kPLJ110SurfaceTrapDecrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[kPLJ110SurfaceTrapLock]          = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapLock },
	[kPLJ110SurfaceTrapUnlock]        = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnlock },
	/*
	 * IOSurfaceClientRelease calls 4 and then 5 for one release: 4 only says the
	 * client is about to go. Releasing at both dropped a surface's mapping while
	 * another IOSurfaceRef of the task still used it (backboardd crashed in
	 * IOSurfaceClientGetSeed reading the unmapped state page).
	 */
	[kPLJ110SurfaceTrapRelease]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapDetach },
	[kPLJ110SurfaceTrapReleaseFailed] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
};

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	if (index >= sizeof(plj110_surface_traps) / sizeof(plj110_surface_traps[0])) {
		plj110_surf_log_once("trap", index);
		return NULL;
	}
	plj110_surf_log_once("trap", index);
	*targetP = this;
	return &plj110_surface_traps[index];
}
#endif /* PLJ110 */
