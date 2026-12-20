/*
 * A55 SMP bring-up for plj110 using XNU's legacy IOCPU interface and PSCI.
 * The architected timer and SGI1 already enter through pe_fiq/sleh_irq.
 * CPU_OFF, suspend and the A76 cores still require separate platform work.
 */
#include <pexpert/arm64/board_config.h>

#if defined(PLJ110)
#include <IOKit/IOCPU.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>
#include <kern/clock.h>
#include <kern/processor.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "PLJ110Board.h"

extern "C" void plj110_legacy_secondary_entry(void);
extern "C" void plj110_secondary_entry(void);
extern "C" boolean_t plj110_cpu_signal_is_enabled(unsigned int cpu);

extern "C" unsigned int plj110_pac_probe_el1(void);

/*
 * CPU_ON and CPU_SUSPEND must use the same reset path. MT6993 needs the
 * PLJ110 EL2 setup in start.s, including the VHE and FGT handling.
 */
static vm_offset_t
plj110_secondary_entry_paddr(void)
{
	void (*entry)(void) = plj110_board() ?
	    &plj110_secondary_entry : &plj110_legacy_secondary_entry;
	return ml_static_vtop((vm_offset_t)entry);
}

struct PLJ110PacSample {
	uint64_t el;
	uint64_t mpidr;
	uint64_t mmfr0;
	uint64_t isar1;
	uint64_t isar2;
	unsigned int result;
};

// initCPU publishes each slot through the existing initialized release store.
static PLJ110PacSample plj110_pac_samples[MAX_CPUS];

static bool
plj110_pac_enabled()
{
	int enabled = 0;
	return plj110_board() &&
	    PE_parse_boot_argn("plj110pac", &enabled, sizeof(enabled)) && enabled == 1;
}

static void
plj110_sample_pac(unsigned int cpu)
{
	PLJ110PacSample &sample = plj110_pac_samples[cpu];
	sample.el = __builtin_arm_rsr64("CurrentEL") >> 2;
	sample.mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	sample.mmfr0 = __builtin_arm_rsr64("ID_AA64MMFR0_EL1");
	sample.isar1 = __builtin_arm_rsr64("ID_AA64ISAR1_EL1");
	sample.isar2 = __builtin_arm_rsr64("S3_0_C0_C6_2");
	const bool address = (sample.isar1 & 0xff0) || (sample.isar2 & 0xf000);
	const bool generic = (sample.isar1 & 0xff000000) || (sample.isar2 & 0x0f00);
	sample.result = 1;
	if (address && generic) {
		uint64_t daif;
		__asm__ volatile("mrs %0, daif; msr daifset, #0xf" : "=r"(daif) :: "memory");
		sample.result = plj110_pac_probe_el1();
		__asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
	}
}

/* PLJ110 FDT hardware IDs use Aff1 = core index. The boot core must be 0. */
static bool
plj110_cpu_valid(const ml_topology_info_t *topology, const ml_topology_cpu_t *cpu)
{
 return cpu != NULL && topology != NULL && cpu->cpu_id < 8 &&
     cpu->phys_id == (cpu->cpu_id << 8) && topology->boot_cpu != NULL &&
     topology->boot_cpu->cpu_id == 0 && topology->boot_cpu->phys_id == 0;
}

class PLJ110CPU;
static PLJ110CPU *plj110_cpus[MAX_CPUS];
static uint32_t plj110_cpus_registered;

/* SMCCC 1.0: x0 is the signed PSCI result; do not assume x1-x17 survive. */
static int32_t
plj110_psci_cpu_on(uint64_t target, uint64_t entry, uint64_t context)
{
	register uint64_t x0 __asm__("x0") = 0xC4000003ULL;
	register uint64_t x1 __asm__("x1") = target;
	register uint64_t x2 __asm__("x2") = entry;
	register uint64_t x3 __asm__("x3") = context;
	__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
	    "x14", "x15", "x16", "x17", "cc", "memory");
	return (int32_t)x0;
}


/*
 * PLJ110 CPU offline facility (boot arg plj110cpuoff; design and firmware
 * evidence in plj110/cpuoff/README.md). Only the MT6993 (plj110) board is
 * supported; on other boards every entry point keeps the legacy
 * behaviour. Bit 0 of plj110cpuoff arms the facility; with it clear,
 * quiesceCPU/haltCPU/initCPU(!boot) panic exactly as before.
 */
#define PLJ110_PSCI_VERSION_FID       0x84000000ULL
#define PLJ110_PSCI_CPU_SUSPEND_FID   0xC4000001ULL
#define PLJ110_PSCI_CPU_OFF_FID       0x84000002ULL
#define PLJ110_PSCI_AFFINITY_INFO_FID 0xC4000004ULL
#define PLJ110_PSCI_FEATURES_FID      0x8400000AULL
/* DTS cpuoff arm,psci-suspend-param; also Linux cpu_psci_cpu_die's state. */
#define PLJ110_PSCI_CPUOFF_STATE      0x00010000ULL
#define PLJ110_PSCI_ALREADY_ON        (-4)

enum plj110_cpuoff_state : uint32_t {
	PLJ110_CPUOFF_ONLINE = 0,
	PLJ110_CPUOFF_QUIESCING = 1,
	PLJ110_CPUOFF_OFF = 2,
	PLJ110_CPUOFF_SUSPENDED = 3,
	PLJ110_CPUOFF_ONLINING = 4,
	PLJ110_CPUOFF_PARKED = 5,
};

static volatile uint32_t plj110_cpuoff_state[MAX_CPUS];
static volatile uint32_t plj110_cpuoff_booted[MAX_CPUS];
static volatile int plj110_cpuoff_mask_cache = -1;

static int
plj110_plj110cpuoff_mask(void)
{
	int cached = __atomic_load_n(&plj110_cpuoff_mask_cache, __ATOMIC_ACQUIRE);
	if (cached >= 0) {
		return cached;
	}
	int v = 0;
	PE_parse_boot_argn("plj110cpuoff", &v, sizeof(v));
	__atomic_store_n(&plj110_cpuoff_mask_cache, v, __ATOMIC_RELEASE);
	return v;
}

/* Also called from the overlay cpu_common.o (ml_cpu_can_exit gate). */
extern "C" int
plj110_cpuoff_facility(void)
{
	return plj110_board() && (plj110_plj110cpuoff_mask() & 1) != 0;
}

static int64_t
plj110_psci_call(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fid;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
	    "x14", "x15", "x16", "x17", "cc", "memory");
	return (int64_t)x0;
}

extern "C" uint32_t
plj110_cpuoff_get_state(unsigned int cpu)
{
	if (cpu >= MAX_CPUS) {
		return PLJ110_CPUOFF_PARKED;
	}
	return __atomic_load_n(&plj110_cpuoff_state[cpu], __ATOMIC_ACQUIRE);
}

extern "C" void
plj110_cpuoff_note_state(unsigned int cpu, uint32_t state)
{
	if (cpu < MAX_CPUS) {
		__atomic_store_n(&plj110_cpuoff_state[cpu], state, __ATOMIC_RELEASE);
	}
}

/* AFFINITY_INFO at the CPU's own affinity level: 0=ON, 1=OFF, 2=ON_PENDING,
 * or a negative PSCI error. Mirrors Linux cpu_psci_cpu_kill's death check. */
extern "C" int64_t
plj110_psci_affinity_info(unsigned int cpu)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	if (cpu >= topology->num_cpus) {
		return -100;
	}
	return plj110_psci_call(PLJ110_PSCI_AFFINITY_INFO_FID,
	    topology->cpus[cpu].phys_id, 0, 0);
}

/* Read-only firmware probe: version, feature availability, per-CPU
 * affinity snapshot. Logged once from startAll when the facility is on. */
extern "C" void
plj110_cpuoff_probe(void)
{
	if (!plj110_cpuoff_facility()) {
		return;
	}
	int64_t ver = plj110_psci_call(PLJ110_PSCI_VERSION_FID, 0, 0, 0);
	int64_t f_off = plj110_psci_call(PLJ110_PSCI_FEATURES_FID,
	    PLJ110_PSCI_CPU_OFF_FID, 0, 0);
	int64_t f_sus = plj110_psci_call(PLJ110_PSCI_FEATURES_FID,
	    PLJ110_PSCI_CPU_SUSPEND_FID, 0, 0);
	IOLog("PLJ110 CPUOFF: psci version=%lld.%lld features cpu_off=%lld "
	    "cpu_suspend=%lld plj110cpuoff=%d depth=%s\n",
	    (long long)((ver >> 16) & 0x7fff), (long long)(ver & 0xffff),
	    (long long)f_off, (long long)f_sus, plj110_plj110cpuoff_mask(),
	    (plj110_plj110cpuoff_mask() & 16) ? "suspend" : "off");
	const ml_topology_info_t *topology = ml_get_topology_info();
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		IOLog("PLJ110 CPUOFF: affinity cpu=%u mpidr=0x%x level0=%lld\n",
		    i, topology->cpus[i].phys_id,
		    (long long)plj110_psci_affinity_info(i));
	}
}

class PLJ110CPU : public IOCPU {
	OSDeclareDefaultStructors(PLJ110CPU);
	const OSSymbol *cpuName = NULL;
	uint32_t initialized = 0; /* release/acquire publication after initCPU sends SGI */

public:
	static void startAll(void *arg, wait_result_t result);
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	kern_return_t startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	uint32_t isInitialized(void) { return __atomic_load_n(&initialized, __ATOMIC_ACQUIRE); }
	void haltCPU(void) APPLE_KEXT_OVERRIDE;
	void signalCPU(IOCPU *target) APPLE_KEXT_OVERRIDE;
	const OSSymbol *getCPUName(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(PLJ110CPU, IOCPU);

bool
PLJ110CPU::start(IOService *provider)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	OSNumber *logical = OSDynamicCast(OSNumber, provider->getProperty("logical-cpu-id"));
	OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));

	if (logical == NULL || reg == NULL || reg->getLength() != sizeof(uint32_t) ||
	    logical->unsigned32BitValue() >= topology->num_cpus) {
		return false;
	}
	const ml_topology_cpu_t *cpu = &topology->cpus[logical->unsigned32BitValue()];
	if (*(const uint32_t *)reg->getBytesNoCopy() != cpu->phys_id) {
		return false;
	}
	bool valid;
	if (plj110_board_x676c()) {
		/* x676c (MT6789): MPIDR Aff1 = core: 0x000-0x500 A55, 0x600/0x700 A76 */
		valid = cpu->phys_id <= 0x700 && (cpu->phys_id & 0xff) == 0;
	} else if (plj110_board()) {
		/* Captured MT6993 FDT uses 0x000..0x700 at Aff1:Aff0. */
		valid = plj110_cpu_valid(topology, cpu);
	} else {
		/* topaz (SM6225): MPIDR Aff1 = cluster, Aff0 = core: 0x0-0x3 A53, 0x100-0x103 A73 */
		valid = (cpu->phys_id >> 8) <= 1 && (cpu->phys_id & 0xff) <= 3;
	}
	if (!valid || topology->num_cpus > PLJ110_SMP_MAX_CPUS) {
		panic("PLJ110 CPU: invalid topology cpu=%u mpidr=0x%x count=%u",
		    cpu->cpu_id, cpu->phys_id, topology->num_cpus);
	}
	if (plj110_board() && cpu == topology->boot_cpu) {
		static const char mark[] = "\nCKPT boot CPU start\n";
		plj110_pstore_append(mark, sizeof(mark) - 1);
	}
	if (!IOCPU::start(provider)) {
		return false;
	}
	cpuName = OSSymbol::withCStringNoCopy(plj110_board() ? "MT6993 core" :
	    plj110_board_x676c() ? (cpu->phys_id >= 0x600 ? "Cortex-A76" : "Cortex-A55") : "Kryo 260");
	if (cpuName == NULL) {
		return false;
	}
	setCPUNumber(cpu->cpu_id);

	ml_processor_info_t info = {};
	info.cpu_id = reinterpret_cast<cpu_id_t>(this);
	info.phys_id = cpu->phys_id;
	info.log_id = cpu->cpu_id;
	info.cluster_id = cpu->cluster_id;
	info.cluster_type = cpu->cluster_type;
	info.l2_cache_id = cpu->l2_cache_id;
	info.l2_cache_size = cpu->l2_cache_size;
	info.l3_cache_id = cpu->l3_cache_id;
	info.l3_cache_size = cpu->l3_cache_size;
	perfmon_interrupt_handler_func pmi_handler = NULL;
	kern_return_t result = ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi_handler);
	if (result != KERN_SUCCESS) {
		panic("PLJ110 CPU: ml_processor_register failed: %d", result);
	}
	if (pmi_handler != NULL) {
		panic("PLJ110 CPU: PMI routing is not implemented");
	}

	registerService();
	__atomic_store_n(&plj110_cpus[cpu->cpu_id], this, __ATOMIC_RELEASE);
	__atomic_add_fetch(&plj110_cpus_registered, 1, __ATOMIC_ACQ_REL);
	if (cpu == topology->boot_cpu) {
		thread_t thread;
		result = kernel_thread_start(&PLJ110CPU::startAll, NULL, &thread);
		if (result != KERN_SUCCESS) {
			panic("PLJ110 CPU: cannot create startup thread: %d", result);
		}
		thread_deallocate(thread);
	}
	return true;
}

/* Do not wait in a nub's start(): matching can be asynchronous or serialized. */
void
PLJ110CPU::startAll(void *arg __unused, wait_result_t result __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t requested = 1;
	PE_parse_boot_argn("cpus", &requested, sizeof(requested));
	IOLog("PLJ110 CPU: requested=%u selected=%u (limit=%u)\n",
	    requested, topology->num_cpus, PLJ110_SMP_MAX_CPUS);

	uint64_t deadline;
	nanoseconds_to_deadline(10 * NSEC_PER_SEC, &deadline);
	while (__atomic_load_n(&plj110_cpus_registered, __ATOMIC_ACQUIRE) != topology->num_cpus) {
		if (mach_absolute_time() > deadline) {
			for (unsigned int i = 0; i < topology->num_cpus; i++) {
				if (__atomic_load_n(&plj110_cpus[i], __ATOMIC_ACQUIRE) == NULL) {
					IOLog("PLJ110 CPU: cpu=%u NOT registered (IOKit matching timeout)\n", i);
				}
			}
			panic("PLJ110 CPU: CPU registration timeout");
		}
		IOSleep(1);
	}
	/*
	 * The shim enters xnu on the core the ADT lists first: topaz gold 0x100
	 * (its silver cluster has no 16K granule), x676c A55 0x000. Check against
	 * the ADT instead of a per-board MPIDR.
	 */
	if (topology->boot_cpu->cpu_id != 0 ||
	    topology->boot_cpu->phys_id != topology->cpus[0].phys_id) {
		panic("PLJ110 CPU: boot CPU 0x%x/%u is not the ADT's cpu0 (0x%x)",
		    topology->boot_cpu->phys_id, topology->boot_cpu->cpu_id,
		    topology->cpus[0].phys_id);
	}
	const bool pac_probe = plj110_pac_enabled();
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		PLJ110CPU *cpu = __atomic_load_n(&plj110_cpus[i], __ATOMIC_ACQUIRE);
		if (pac_probe) {
			IOLog("PLJ110 PAC: begin cpu=%u\n", i);
		}
		kern_return_t kr = processor_start(cpu->machProcessor);
		if (kr != KERN_SUCCESS) {
			panic("PLJ110 CPU: cpu=%u processor_start failed: %d", i, kr);
		}
		/* processor_start() is asynchronous for secondaries in this XNU. */
		nanoseconds_to_deadline(5 * NSEC_PER_SEC, &deadline);
		while (__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE) == 0 ||
		    !plj110_cpu_signal_is_enabled(i)) {
			if (mach_absolute_time() > deadline) {
				IOLog("PLJ110 CPU: cpu=%u mpidr=0x%x NOT alive after 5s\n",
				    i, topology->cpus[i].phys_id);
				panic("PLJ110 CPU: cpu=%u startup timeout (reset/MMU/GIC/SGI)", i);
			}
			IOSleep(1);
		}
		IOLog("PLJ110 CPU: cpu=%u mpidr=0x%x came alive; SGI1 OK\n",
		    i, topology->cpus[i].phys_id);
		if (pac_probe) {
			const PLJ110PacSample &sample = plj110_pac_samples[i];
			IOLog("PLJ110 PAC: end cpu=%u EL%llu mpidr=%llx mmfr0=%llx isar1=%llx isar2=%llx result=%#x\n",
			    i, sample.el, sample.mpidr, sample.mmfr0, sample.isar1,
			    sample.isar2, sample.result);
		}
	}
	if (plj110_cpuoff_facility()) {
		plj110_cpuoff_probe();
	}
	/* Publish exactly once, after every selected CPU has completed initCPU(). */
	ml_cpu_init_completed();
	__atomic_load_n(&plj110_cpus[topology->boot_cpu->cpu_id], __ATOMIC_ACQUIRE)->cpusRunning();
	IOService::publishResource(gIOAllCPUInitializedKey, kOSBooleanTrue);
	ml_set_max_cpus(topology->max_cpu_id + 1);
	IOLog("PLJ110 CPU: %u/%u CPUs initialized, SGI1 verified\n",
	    topology->num_cpus, topology->num_cpus);
	thread_terminate(current_thread());
}

void
PLJ110CPU::free(void)
{
	OSSafeReleaseNULL(cpuName);
	IOCPU::free();
}

void
PLJ110CPU::initCPU(bool boot)
{
	if (!boot && !plj110_cpuoff_facility()) {
		panic("PLJ110 CPU: cpu=%u resume is not implemented", getCPUNumber());
	}
	assert(cpu_number() == (int)getCPUNumber());

	if (boot && plj110_pac_enabled()) {
		plj110_sample_pac(getCPUNumber());
	}

	ml_broadcast_cpu_event(CPU_BOOTED, getCPUNumber());

	/* Secondary startup runs at splsched: queue the self-IPI and return.
	 * startAll waits for its delivery after the startup thread unmasks IRQs.
	 * Waiting here with DAIF.I set would deadlock every secondary. */
	signalCPU(this);
	setCPUState(kIOCPUStateRunning);
	kprintf("PLJ110 CPU: cpu=%u entered initCPU mpidr=0x%llx EL%llu IRQs=%u\n",
	    getCPUNumber(), __builtin_arm_rsr64("MPIDR_EL1") & 0xffffULL,
	    __builtin_arm_rsr64("CurrentEL") >> 2, ml_get_interrupts_enabled());
	__atomic_store_n(&initialized, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&plj110_cpuoff_booted[getCPUNumber()], 1, __ATOMIC_RELEASE);
	if (!boot) {
		__atomic_store_n(&plj110_cpuoff_state[getCPUNumber()],
		    PLJ110_CPUOFF_ONLINE, __ATOMIC_RELEASE);
		IOLog("PLJ110 CPUOFF: cpu=%u hot-online complete\n", getCPUNumber());
	}
}

void
PLJ110CPU::signalCPU(IOCPU *target)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	unsigned int logical = target->getCPUNumber();
	if (logical >= topology->num_cpus) {
		panic("PLJ110 CPU: invalid SGI target %u", logical);
	}
	/* Use the TARGET affinity, including Aff1, never the sender's MPIDR. */
	uint64_t mpidr = topology->cpus[logical].phys_id;
	unsigned int aff0 = mpidr & 0xff;
	if (aff0 >= 16) {
		panic("PLJ110 CPU: SGI target requires unsupported range selector");
	}
	uint64_t sgi = (((mpidr >> 32) & 0xff) << 48) |
	    (((mpidr >> 16) & 0xff) << 32) |
	    (((mpidr >> 8) & 0xff) << 16) |
	    ((uint64_t)PLJ110_IPI_SGI << 24) | (1ULL << aff0);
	__builtin_arm_dsb(DSB_ISHST);
	__builtin_arm_wsr64("ICC_SGI1R_EL1", sgi);
	__builtin_arm_isb(ISB_SY);
}

kern_return_t
PLJ110CPU::startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr)
{
	const ml_topology_cpu_t *cpu = &ml_get_topology_info()->cpus[getCPUNumber()];
	/* cpu_start() passes NULL,NULL: x20/x21 are set by LowResetVectorBase. */
	if (start_paddr != 0 || arg_paddr != 0 || cpu == ml_get_topology_info()->boot_cpu) {
		panic("PLJ110 CPU: cpu=%u unsupported restart", getCPUNumber());
	}
	unsigned int me = getCPUNumber();
	uint32_t off_state = __atomic_load_n(&plj110_cpuoff_state[me], __ATOMIC_ACQUIRE);
	bool hot = __atomic_load_n(&plj110_cpuoff_booted[me], __ATOMIC_ACQUIRE) != 0;
	if (__atomic_load_n(&initialized, __ATOMIC_ACQUIRE) != 0 ||
	    (hot && off_state != PLJ110_CPUOFF_OFF &&
	    off_state != PLJ110_CPUOFF_SUSPENDED)) {
		panic("PLJ110 CPU: cpu=%u unsupported restart", me);
	}
	if (hot) {
		__atomic_store_n(&plj110_cpuoff_state[me], PLJ110_CPUOFF_ONLINING,
		    __ATOMIC_RELEASE);
	}
	vm_offset_t entry = plj110_secondary_entry_paddr();
	IOLog("PLJ110 CPU: cpu=%u CPU_ON target=0x%x entry_pa=0x%llx context=%u\n",
	    getCPUNumber(), cpu->phys_id, (uint64_t)entry, getCPUNumber());
	if (plj110_board() && !hot && me == 1) {
		static const char mark[] = "\nCKPT CPU1 CPU_ON\n";
		plj110_pstore_append(mark, sizeof(mark) - 1);
	}
	__builtin_arm_dsb(DSB_SY);
	int32_t rc = plj110_psci_cpu_on(cpu->phys_id, entry, getCPUNumber());
	IOLog("PLJ110 CPU: cpu=%u PSCI CPU_ON rc=%d\n", getCPUNumber(), rc);
	/* cpu_start() discards PE_cpu_start's return; do not silently carry on. */
	if (rc != 0 && !hot) {
		panic("PLJ110 CPU: cpu=%u NOT alive: PSCI CPU_ON rc=%d", getCPUNumber(), rc);
	}
	if (rc != 0) {
		/* Hot re-online failure must not panic the machine for one core.
		 * The cpuoff manager confirms liveness itself (initialized flag
		 * + AFFINITY_INFO) and blacklists a core that does not come
		 * back; see plj110/cpuoff/README.md. */
		IOLog("PLJ110 CPUOFF: cpu=%u CPU_ON rc=%d on hot re-online\n", me, rc);
		if (rc == PLJ110_PSCI_ALREADY_ON && off_state == PLJ110_CPUOFF_SUSPENDED) {
			/* Suspend-depth wake hypothesis (probe item): the SGI is
			 * the wake event for a core parked in CPU_SUSPEND. */
			signalCPU(this);
			IOLog("PLJ110 CPUOFF: cpu=%u SGI wake issued after ALREADY_ON\n", me);
			return KERN_SUCCESS;
		}
		__atomic_store_n(&plj110_cpuoff_state[me], PLJ110_CPUOFF_PARKED,
		    __ATOMIC_RELEASE);
		IOLog("PLJ110 CPUOFF: cpu=%u re-online failed; core parked until reboot\n", me);
	}
	return KERN_SUCCESS;
}

void
PLJ110CPU::quiesceCPU(void)
{
	unsigned int cpu = getCPUNumber();
	if (!plj110_cpuoff_facility() || cpu == 0) {
		panic("PLJ110 CPU: CPU quiesce is not implemented");
	}
	/* The little cluster (cpu0-3) is never offlined: the factory core_ctl
	 * keeps min_cpus={4,0,0}, and cpu0 is the boot CPU. */
	if (cpu < 4) {
		panic("PLJ110 CPU: cpu=%u quiesce refused (little cluster)", cpu);
	}
	/*
	 * We run on the target CPU (its idle thread, on the interrupt stack)
	 * from cpu_sleep() via PE_cpu_machine_quiesce(). The frozen path has
	 * already migrated this CPU's timers (ml_cpu_down), disabled CPU
	 * signaling and cleaned the D-cache to PoC. Returning from here
	 * makes cpu_sleep() panic ("zombie processor"), so the success path
	 * must not return: PSCI CPU_OFF / CPU_SUSPEND(powerdown) do not
	 * return on success. If the firmware refuses, park in WFI instead
	 * of returning; the scheduler has already removed this CPU and the
	 * manager treats it as lost for this boot.
	 */
	__atomic_store_n(&plj110_cpuoff_state[cpu], PLJ110_CPUOFF_QUIESCING,
	    __ATOMIC_RELEASE);
	__atomic_store_n(&initialized, 0, __ATOMIC_RELEASE);
	setCPUState(kIOCPUStateStopped);
	int suspend = (plj110_plj110cpuoff_mask() & 16) != 0;
	IOLog("PLJ110 CPUOFF: cpu=%u quiesce depth=%s\n", cpu,
	    suspend ? "suspend" : "off");
	__asm__ volatile("msr DAIFSet, #0xf" ::: "memory");
	const ml_topology_cpu_t *tcpu = &ml_get_topology_info()->cpus[cpu];
	vm_offset_t entry = plj110_secondary_entry_paddr();
	int64_t rc = 0;
	for (int attempt = 0; attempt < 4; attempt++) {
		bool use_suspend = suspend && attempt < 2;
		if (use_suspend) {
			rc = plj110_psci_call(PLJ110_PSCI_CPU_SUSPEND_FID,
			    PLJ110_PSCI_CPUOFF_STATE, entry, cpu);
		} else {
			rc = plj110_psci_call(PLJ110_PSCI_CPU_OFF_FID,
			    PLJ110_PSCI_CPUOFF_STATE, 0, 0);
		}
		/* Any return is a refusal: a successful powerdown does not
		 * come back here (wake re-enters at the reset vector). */
		IOLog("PLJ110 CPUOFF: cpu=%u psci %s attempt=%d rc=%lld\n", cpu,
		    use_suspend ? "CPU_SUSPEND" : "CPU_OFF", attempt,
		    (long long)rc);
		(void)tcpu;
	}
	__atomic_store_n(&plj110_cpuoff_state[cpu], PLJ110_CPUOFF_PARKED,
	    __ATOMIC_RELEASE);
	IOLog("PLJ110 CPUOFF: cpu=%u PARKED after psci refusal rc=%lld; "
	    "core lost until reboot\n", cpu, (long long)rc);
	for (;;) {
		__asm__ volatile("wfi" ::: "memory");
	}
}

void
PLJ110CPU::haltCPU(void)
{
	panic("PLJ110 CPU: CPU halt/suspend is not implemented");
}

const OSSymbol *
PLJ110CPU::getCPUName(void)
{
	return cpuName;
}

/* Manager-side liveness check: the target CPU's initCPU publication. */
extern "C" uint32_t
plj110_cpu_is_initialized(unsigned int cpu)
{
	if (cpu >= MAX_CPUS) {
		return 0;
	}
	PLJ110CPU *c = __atomic_load_n(&plj110_cpus[cpu], __ATOMIC_ACQUIRE);
	return c != NULL ? c->isInitialized() : 0;
}
#endif /* PLJ110 */
