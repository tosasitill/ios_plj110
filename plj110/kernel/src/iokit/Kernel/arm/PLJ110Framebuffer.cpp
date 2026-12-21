/*
 * Built-in IOMobileFramebuffer for PLJ110: the ABL's continuous-splash
 * framebuffer (1080x2400 a8r8g8b8 in RAM, the panel scans it out by
 * itself) as the main display, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask. iOS 27 sends 0x6e0 bytes with these fields
 *      0x48 later; the user client normalizes it to this layout.
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. Off fades the panel out over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, 0) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI by default: boot-arg plj110fb_noconsole=1 stops drawing it from
 * the first swap on (it still reaches the persistent log; panics draw).
 */
#include <libkern/version.h>
#include "PLJ110Surface.h"
#include "PLJ110Board.h"
#include "PLJ110Desktop.h"
#include "PLJ110DisplayGeometry.h"
#include "PLJ110DisplayCadence.h"
#include "PLJ110DisplayMode.h"
#include <sys/sysctl.h>
static uint64_t plj110_fb_present_seq;

/*
 * Diagnostic logging enabled by the exact boot-arg token plj110vf, the same token
 * the userspace capture reads. It only raises the sample density and adds
 * layer/damage lines: no panel timing, copy or compositing decision changes.
 */
static bool
plj110_diag_logging(void)
{
	static int enabled = -1;
	if (enabled < 0) {
		enabled = 0;
		char *args = PE_boot_args();
		for (const char *p = args; p != NULL && *p != 0;) {
			while (*p != 0 && (unsigned char)*p <= 32)
				p++;
			const char *end = p;
			while (*end != 0 && (unsigned char)*end > 32)
				end++;
			if (end - p == 4 && memcmp(p, "plj110vf", 4) == 0)
				enabled = 1;
			p = end;
		}
		if (enabled)
			IOLog("PLJ110 DIAG: plj110vf active; panel sampler 64x64, layer and damage rectangles logged\n");
	}
	return enabled != 0;
}

extern "C" int plj110_lk_gui_present(void);
extern "C" uint64_t plj110_lk_gui_target(unsigned slot);   /* gpu-wait double buffer, pe_serial.c */
extern "C" unsigned plj110_lk_gui_shown(void);
extern "C" uint64_t plj110_lk_gui_target_surface(uint64_t pa); /* zero-copy present, pe_serial.c */
extern "C" uint64_t plj110_lk_gui_target_surfaces(uint64_t pa0, uint64_t pa1); /* HWCOMPOSE */
extern "C" int plj110_perf(unsigned bit);             /* plj110g feature mask, pe_serial.c */
extern "C" void plj110_ui_swap(void);                 /* UI boost activity, plj110_gpu_dependencies.c */
extern "C" void plj110_set_display_dark(int dark);    /* governor: screen-off clocks, plj110_gpu_dependencies.c */
extern "C" void (*plj110_render_done_hook)(uint64_t completed);   /* PLJ110RenderEngine.inc */
extern "C" int plj110_lk_gui_busy(void);
extern "C" int plj110_lk_gui_te_consume(void);
extern "C" int plj110_lk_gui_armed_state(void);
extern "C" int plj110_lk_gui_dsi_busy(void);
static uint32_t get32(const uint8_t *p, uint32_t off);
static bool plj110_blend_enabled(void);
extern "C" int plj110_lk_gui_cancel(void);
extern "C" void plj110_lk_gui_probe(void);
extern "C" int plj110_lk_overlay(unsigned index, uint64_t *address, uint64_t *bytes,
    unsigned *engine, uint32_t *pitch, uint32_t *height);
extern "C" int plj110_lk_overlay_level(void);
extern "C" int plj110_arg(const char *name, int def);
extern "C" int plj110_lk_panel_dcs(const uint8_t *data, unsigned len, int readback, uint32_t rd[4]);
extern "C" int plj110_lk_panel_set_rate(unsigned hz);
#include "PLJ110ScanoutPool.h"   /* NativeMetal V2 Phase 5 scan-out pool (render service seam) */
class AppleCLCD;
static void plj110_scanout_init(uint32_t hz, uint32_t row_bytes);
static bool plj110_scanout_tick(AppleCLCD *fb);
static bool plj110_scanout_leased(void);
static void plj110_scanout_note_skip(void);
extern "C" int plj110_lk_panel_probe(uint64_t timeout, uint64_t te[5], uint64_t xfer[2]);

extern "C" void plj110_watchdog_pet(void);   /* osfmk/arm64/plj110_early.c */
extern "C" int plj110_render_display_try_enter(void);
extern "C" void plj110_render_owner_leave(void);
extern "C" bool plj110_render_parked(void);
extern "C" bool plj110_render_async_on(void);
extern "C" uint64_t plj110_render_async_enqueued(void);
extern "C" uint64_t plj110_render_async_completed(void);
extern "C" int plj110_console_muted;     /* osfmk/console/serial_console.c */
extern "C" void plj110_console_retarget(vm_offset_t va);   /* osfmk/console/video_console.c */
extern "C" void (*plj110_console_show_hook)(void);
extern "C" void topaz_modem_init(void);
extern "C" void plj110_busy_init(void);              /* iokit/Kernel/arm/PLJ110Busy.cpp (boot-arg plj110busy=N) */             /* iokit/Kernel/arm/TopazModem.cpp (boot-arg modem=1) */
extern "C" int plj110_console_copy_dirty(void *dst);

/*
 * topaz: a surface the MDP may still be fetching counts as in use, so
 * CoreAnimation does not render into it. IOSurfaceClientIsInUse (iOS 16.7)
 * reads the u64 at +0x18 of the shared state page; held from SwapEnd until
 * one vsync after the next frame replaced it on the panel.
 */
static void
plj110_hold(PLJ110Surface *s, bool on)
{
	if (plj110_board_x676c()) {
		return;
	}
	OSAddAtomic64(on ? 1 : -1, (volatile SInt64 *)((uint8_t *)s->state->getBytesNoCopy() + 0x18));
}

static void
plj110_hold_set(PLJ110Surface **set, bool on)
{
	for (uint32_t i = 0; i < 4; i++) {
		if (set[i] != NULL && !on) {
			plj110_hold(set[i], false);
			set[i]->release();
			set[i] = NULL;
		}
	}
}
class AppleCLCD;
static AppleCLCD *plj110_cons_fb;
static void plj110_cons_show(void);
class OSDictionary;
static void plj110_bl_log(const char *who, OSDictionary *d);
extern "C" void plj110_dcache_clean(vm_offset_t addr, unsigned length);  /* osfmk/arm/caches.c */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

static volatile uint32_t *sMtkDsi = NULL;
static volatile uint32_t *sMtkMutex = NULL;
static volatile uint32_t *sMtkWdt = NULL;

static void
mtk_dsi_push_hw(void)
{
	if (!plj110_board_x676c()) {
		return;
	}
	/*
	 * Native MT6789 DSI scanout on ili7835 panel at 60 Hz VSYNC.
	 * Replaces the bare-metal shim CPU 7 display pump.
	 */
	if (sMtkDsi == NULL) {
		sMtkDsi = (volatile uint32_t *)ml_io_map(0x14013000, 0x1000);
	}
	if (sMtkMutex == NULL) {
		sMtkMutex = (volatile uint32_t *)ml_io_map(0x14001000, 0x1000);
	}
	if (sMtkWdt == NULL) {
		sMtkWdt = (volatile uint32_t *)ml_io_map(0x10007000, 0x1000);
	}
	if (sMtkWdt != NULL) {
		sMtkWdt[0x08 / 4] = 0x1971; /* Kick MTK TOPRGU watchdog */
	}
	if (sMtkDsi != NULL && sMtkMutex != NULL) {
		sMtkDsi[0x0c / 4] = 0;   /* DSI_INTSTA */
		sMtkMutex[0x20 / 4] = 1; /* MUTEX0_EN */
		sMtkDsi[0x00 / 4] = 0;   /* DSI_START = 0 */
		sMtkDsi[0x00 / 4] = 1;   /* DSI_START = 1 */
	}
}

#if defined(PLJ110)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <kern/thread_call.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <sys/proc.h>

/* Measure the panel's real TE period and one frame's DSI transfer time (see
 * plj110_lk_panel_measure). Returns the median TE period in us, 0 on failure. */
static unsigned
plj110_panel_probe_log(const char *when, unsigned *xfer_us_out)
{
	uint64_t timeout, te[5] = {}, xfer[2] = {};
	nanoseconds_to_absolutetime(50000000ULL, &timeout);
	int r = 0;
	for (unsigned tries = 0; tries < 200 && (r = plj110_lk_panel_probe(timeout, te, xfer)) == 0; tries++) IOSleep(1);
	if (r != 1) {
		IOLog("PLJ110 PANEL %s: probe failed r=%d (0 busy, -1 unavailable, -2 no TE in 50 ms, -3 DSI busy > 50 ms)\n", when, r);
		return 0;
	}
	unsigned p[4];
	for (unsigned i = 0; i < 4; i++) {
		uint64_t ns = 0; absolutetime_to_nanoseconds(te[i + 1] - te[i], &ns); p[i] = (unsigned)(ns / 1000);
	}
	unsigned sorted[4]; memcpy(sorted, p, sizeof(sorted));
	for (unsigned i = 0; i < 4; i++) for (unsigned j = i + 1; j < 4; j++) if (sorted[j] < sorted[i]) { unsigned t = sorted[i]; sorted[i] = sorted[j]; sorted[j] = t; }
	unsigned median = (sorted[1] + sorted[2]) / 2;
	uint64_t xns = 0; absolutetime_to_nanoseconds(xfer[1] - xfer[0], &xns);
	unsigned xus = (unsigned)(xns / 1000);
	if (xfer_us_out) *xfer_us_out = xus;
	IOLog("PLJ110 PANEL %s: TE periods us=%u/%u/%u/%u median=%u (~%u.%u Hz) frame push DSI busy %u us (%s)\n",
	    when, p[0], p[1], p[2], p[3], median, median ? 1000000 / median : 0, median ? (10000000 / median) % 10 : 0, xus,
	    median && xus < median ? "fits one refresh" : "LONGER than one refresh: tearing risk");
	return median;
}

/*
 * Parallel fused present copy (present/backboardd pipeline, r2194 log):
 * the steady-state present is a 13.8 MB CPU copy plus a whole-surface
 * dc civac acquire, measured copy_avg 1.3-1.6 ms, all on the display
 * workloop -- the same thread that posts the 120 Hz vsync notify to
 * backboardd and polls TE every 100 us (late_max 2-3 ms, TE poll gaps
 * to 1.9 ms, ~7% of submits starting >480 us after TE). The copy is
 * split into row bands: the workloop copies band 0, three dedicated
 * helper threads copy bands 1-3, each invalidating its own source band
 * first and writing its edge columns from the source (no WC readback).
 * The workloop then waits on the barrier; the LK submit still happens
 * only after every band's WC stores are drained (helper dsb before
 * signalling done, presentFill dsb before plj110QueuePresent), so slot
 * ownership, double-buffer and TE rules are unchanged. Any setup or
 * contention failure falls back to the serial draw_canvas path.
 * Counters are workloop-only and logged per cadence window.
 */
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t, void *, integer_t, thread_t *);
static constexpr unsigned plj110_copy_bands = 4;
struct PLJ110CopyJob {
	uint8_t *panel;			/* panel slot base */
	uint32_t panel_stride;
	const uint8_t *src;		/* logical surface pixels */
	uint32_t src_stride;
	uint32_t width, height;
	bool acquire;			/* claimed gpuDirty acquire to discharge */
	uintptr_t acquire_va;
	uint64_t acquire_length;
	uint64_t acquire_src_offset;	/* src - acquire_va */
};
static IOLock *plj110_copy_lock;
static PLJ110CopyJob plj110_copy_job;
static uint64_t plj110_copy_generation;
static unsigned plj110_copy_helpers_ready;
static unsigned plj110_copy_done;
static bool plj110_copy_busy;
static uint64_t plj110_copy_frames, plj110_copy_fallbacks;
static uint64_t plj110_copy_wait_ns, plj110_copy_wait_max_ns;

static void
plj110_copy_band_work(const PLJ110CopyJob &job, unsigned band)
{
	uint32_t y0 = 0, y1 = 0;
	plj110_present_copy_band(job.height, plj110_copy_bands, band, &y0, &y1);
	if (job.acquire) {
		uint64_t begin = job.acquire_src_offset + (uint64_t)y0 * job.src_stride;
		uint64_t end = job.acquire_src_offset + (uint64_t)y1 * job.src_stride;
		if (end > job.acquire_length) end = job.acquire_length;
		if (begin < end)
			plj110_surface_cpu_invalidate_range(job.acquire_va + begin, end - begin);
		if (band == 0) {
			/* Head/tail outside the pixel rows (plane offset, padding
			 * past the last row) still belongs to the claimed acquire. */
			if (job.acquire_src_offset != 0)
				plj110_surface_cpu_invalidate_range(job.acquire_va,
				    job.acquire_src_offset < job.acquire_length ?
				    job.acquire_src_offset : job.acquire_length);
			uint64_t tail = job.acquire_src_offset + (uint64_t)job.height * job.src_stride;
			if (tail < job.acquire_length)
				plj110_surface_cpu_invalidate_range(job.acquire_va + tail,
				    job.acquire_length - tail);
		}
	}
	uint8_t *content = job.panel + PLJ110_FILL_CENTER_X * 4;
	for (uint32_t y = y0; y < y1; y++)
		memcpy(content + (uint64_t)y * job.panel_stride,
		    job.src + (uint64_t)y * job.src_stride, (size_t)job.width * 4);
	plj110_center_edges_from_source(job.panel, job.panel_stride,
	    job.src, job.src_stride, y0, y1);
}

static void
plj110_copy_helper(void *arg, wait_result_t)
{
	const unsigned band = (unsigned)(uintptr_t)arg;
	uint64_t seen = 0;
	for (;;) {
		PLJ110CopyJob job;
		IOLockLock(plj110_copy_lock);
		while (plj110_copy_generation == seen)
			IOLockSleep(plj110_copy_lock, &plj110_copy_generation, THREAD_UNINT);
		seen = plj110_copy_generation;
		job = plj110_copy_job;
		IOLockUnlock(plj110_copy_lock);
		plj110_copy_band_work(job, band);
		/* Drain this band's WC stores before signalling done: the
		 * workloop's dsb cannot drain another CPU's write-combine
		 * buffers, and the LK submit must not fetch a half-written
		 * band. */
		__asm__ volatile ("dsb sy" ::: "memory");
		IOLockLock(plj110_copy_lock);
		if (++plj110_copy_done == plj110_copy_bands - 1)
			IOLockWakeup(plj110_copy_lock, &plj110_copy_done, false);
		IOLockUnlock(plj110_copy_lock);
	}
}

static bool
plj110_copy_helpers_start(void)
{
	if (plj110_copy_helpers_ready == plj110_copy_bands - 1)
		return true;
	if (plj110_copy_lock == NULL) {
		plj110_copy_lock = IOLockAlloc();
		if (plj110_copy_lock == NULL)
			return false;
	}
	while (plj110_copy_helpers_ready < plj110_copy_bands - 1) {
		thread_t thread = THREAD_NULL;
		/* Same priority as the render async worker: a band is ~0.4 ms
		 * of copy and the present barrier waits on it. */
		if (kernel_thread_start_priority(plj110_copy_helper,
		    (void *)(uintptr_t)(plj110_copy_helpers_ready + 1), 92,
		    &thread) != KERN_SUCCESS)
			break;
		thread_deallocate(thread);
		plj110_copy_helpers_ready++;
	}
	static bool logged;
	if (!logged) {
		logged = true;
		IOLog("PLJ110 DISPLAY copy-par: %u helper threads, %u bands %s\n",
		    plj110_copy_helpers_ready, plj110_copy_bands,
		    plj110_copy_helpers_ready == plj110_copy_bands - 1 ?
		    "ON" : "unavailable;serial present copy");
	}
	return plj110_copy_helpers_ready == plj110_copy_bands - 1;
}

/* Copy the fused lone-fullscreen frame (interior + edges) in parallel.
 * Returns false without touching the panel when helpers are unavailable
 * or a copy is already in flight; the caller then discharges any claimed
 * acquire itself and takes the serial path. */
static bool
plj110_present_copy_parallel(uint8_t *panel, uint32_t panel_stride,
    const uint8_t *src, uint32_t src_stride, uint32_t width, uint32_t height,
    bool acquire, uintptr_t acquire_va, uint64_t acquire_length)
{
	if (height < 512 || !plj110_copy_helpers_start())
		return false;
	PLJ110CopyJob job = {};
	job.panel = panel;
	job.panel_stride = panel_stride;
	job.src = src;
	job.src_stride = src_stride;
	job.width = width;
	job.height = height;
	job.acquire = acquire;
	job.acquire_va = acquire_va;
	job.acquire_length = acquire_length;
	job.acquire_src_offset = acquire ? (uint64_t)((uintptr_t)src - acquire_va) : 0;
	IOLockLock(plj110_copy_lock);
	if (plj110_copy_busy) {
		IOLockUnlock(plj110_copy_lock);
		return false;
	}
	plj110_copy_busy = true;
	plj110_copy_job = job;
	plj110_copy_done = 0;
	plj110_copy_generation++;
	IOLockWakeup(plj110_copy_lock, &plj110_copy_generation, false);
	IOLockUnlock(plj110_copy_lock);
	plj110_copy_band_work(job, 0);
	const uint64_t wait_began = mach_absolute_time();
	IOLockLock(plj110_copy_lock);
	while (plj110_copy_done < plj110_copy_bands - 1)
		IOLockSleep(plj110_copy_lock, &plj110_copy_done, THREAD_UNINT);
	plj110_copy_busy = false;
	IOLockUnlock(plj110_copy_lock);
	uint64_t wait_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - wait_began, &wait_ns);
	plj110_copy_frames++;
	plj110_copy_wait_ns += wait_ns;
	if (wait_ns > plj110_copy_wait_max_ns)
		plj110_copy_wait_max_ns = wait_ns;
	return true;
}

enum {
	kPLJ110FBGetLayerDefaultSurface  = 3,
	kPLJ110FBSwapBegin               = 4,
	kPLJ110FBSwapEnd                 = 5,
	kPLJ110FBSwapWait                = 6,
	kPLJ110FBGetID                   = 7,
	kPLJ110FBGetDisplaySize          = 8,
	kPLJ110FBRequestPowerChange      = 12,
	kPLJ110FBIsMainDisplay           = 18,
	kPLJ110FBGetDotPitch             = 28,
	kPLJ110FBNotifications           = 72,
};

#define PLJ110_FB_SWAP_REC_SIZE          0x46c
/* iOS 27 (24A446) SwapEnd: 0x6e0 bytes, same field order, swap id onwards moved up by 0x48. */
#define PLJ110_FB_SWAP_REC27_SIZE        0x6e0
#define PLJ110_FB_SWAP_REC27_SHIFT       0x48
#define PLJ110_FB_LAYERS                 4
#define PLJ110_FB_FADE_STEPS             30      /* ~0.5 s at 60 Hz */
#define PLJ110_FB_MAX_NITS               500     /* IOMFBBrightnessLevel at panel DBV 0x7ff */
/* PLJ110 ac287 (oplus DT): DBV 1..4094, normal max 3515 (above = HBM), default
 * 35%. oplus_panel_set_backlight_cmdq writes level>>8, level&0xff into the
 * 51 00 00 template and drops level 1, so the floor is 2. */
#define PLJ110_BL_DBV_MIN                   2
#define PLJ110_BL_DBV_MAX                   3515
#define PLJ110_BL_DBV_DEFAULT               1433
/* Display identity CoreBrightness reads from the display service
 * (CBDisplayModuleHIDiOS initWithDevice: queries "VendorID", "ProductID"
 * and "kUSBContainerID", 20H392). Nothing published any of them: VID/PID
 * stayed 0 (CB's default curve configuration still applies) and, with no
 * container ID, CB created an ad-hoc UUID per boot, so its per-display
 * preference state (DisplayPreferences -> <UUID> -> AutoBrightnessCurve)
 * could never persist or be seeded. Stable synthetics for this panel -
 * the MT6993 panel stack exposes no EDID identity. The container ID must
 * match the kern_exec CoreBrightness seed verbatim; the host test
 * plj110/display/test_autobright_seed.py asserts the equality. */
#define PLJ110_DISPLAY_VENDOR_ID            0x5839
#define PLJ110_DISPLAY_PRODUCT_ID           0x0287
#define PLJ110_DISPLAY_CONTAINER_ID         "7C9E6993-1102-4A5B-8C7D-202611270001"
#define PLJ110_FB_NOTIFY_TYPES           8
#define PLJ110_FB_NOTIFY_VSYNC           5
#define PLJ110_FB_VSYNC_US               16667
#define PLJ110_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel */
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as the iPhone X panel, 1125x2436 (375x812 points @3x), and the
 * centered 1080x2400 part of it is shown on the 1080x2400 panel.
 * Boot-arg plj110fb_native=1 presents the real panel size instead.
 */
#define PLJ110_FB_LOGICAL_W              1125
#define PLJ110_FB_LOGICAL_H              2436
#define PLJ110_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	IOTimerEventSource *fPLJ110PresentTimer;
	IOTimerEventSource *fPLJ110ModeTimer;
	uint64_t fPLJ110PresentBegan, fPLJ110LastPoll;
	uint64_t fCadenceTEFrames, fCadenceTETimeouts, fCadenceTEWaitNs, fCadenceTEGapNs;
	uint64_t            fVsyncCount;
	uint32_t            fTickHz;
	uint64_t            fTickPeriod, fTickDeadline;
	uint64_t            fCadenceStart, fCadenceTicks, fCadenceCopies, fCadenceSubmits;
	uint64_t            fCadenceMissed, fCadenceGpuBusy, fCadenceDisplayBusy;
	uint64_t            fCadenceCopyNs, fCadenceMaxCopyNs, fCadenceMaxLateNs;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);
	static void plj110PresentFired(OSObject *owner, IOTimerEventSource *sender);
	static void plj110ModeFired(OSObject *owner, IOTimerEventSource *sender);
	void plj110QueuePresent(unsigned slot = 0, bool force = false);
	bool plj110QueuePresentSurface(uint64_t pa);
	bool plj110QueuePresentSurfaces(uint64_t pa0, uint64_t pa1);
	bool plj110TryZeroCopyPresent(const uint8_t *rec, uint32_t layout);
	void plj110CommitScanoutHold(unsigned slot);
	void plj110ModeTick(void);
	bool plj110FrameFencePendingLocked(void);
	uint64_t plj110FrameFenceWaitSeqLocked(const uint8_t *rec,
	    const uint64_t seqs[4]) const;
	void scheduleVsync(IOTimerEventSource *sender);
	/* gpu-wait (plj110g bit 4): a tick that found the pending frame still rendering
	 * arms fPLJ110GpuWait; the render worker's completion hook then fires
	 * fPLJ110GpuTimer on this workloop, which presents at once instead of on the
	 * next 120 Hz tick. Presents are still TE-gated by plj110QueuePresent. */
	IOTimerEventSource *fPLJ110GpuTimer;
	static void plj110GpuDoneFired(OSObject *owner, IOTimerEventSource *sender);
	void plj110TryPresentLocked(bool tick, uint64_t count);
	bool plj110RecDoubleOK(const uint8_t *rec);
	void plj110GpuWaitSetup(void);
public:
	void plj110GpuTimerArm(void) { if (fPLJ110GpuTimer != NULL) fPLJ110GpuTimer->setTimeoutUS(1); }
	/* RequestPowerChange caller holds fLock; keep timer internals private. */
	void plj110PowerTimerArm(void) {
		if (!fPowerOff) fTickDeadline = mach_absolute_time();
		if (fVsync != NULL) fVsync->setTimeoutUS(1);
	}
	void plj110ModeTimerArm(void) {
		if (fPLJ110ModeTimer != NULL) fPLJ110ModeTimer->setTimeoutUS(1);
	}
private:

public:
	volatile bool fPLJ110GpuWait;
	volatile uint64_t fPLJ110WaitSeq;
	struct plj110_display_switch fPLJ110Mode;
	volatile uint32_t fPLJ110ModeRequest;
	uint64_t fPendProducerSeq[4];
	uint64_t fReadyProducerSeq[4];
	uint64_t      fCadenceGpuDone, fCadenceGpuDoneLate, fCadenceDouble, fCadenceDoubleRefresh;
	uint64_t      fCadenceSwapArm; /* swaps that armed gpu-wait at swap time */
	/* Read-only black-band diagnostics (558): DSI start observed >480 us after
	 * the previous TE poll; GPU work in flight when a frame is copied; a layer
	 * surface that received new GPU work after its SwapEnd sample. */
	uint64_t      fDiagTELate, fDiagCopyInflight, fDiagSurfAfterSwap, fDiagSurfAfterSwapBusy;
	uint64_t      fCadenceDroppedFence;
	uint64_t      fCadenceFenceLayers, fCadenceFenceTagged, fCadenceFenceGlobal;
	uint64_t      fCadenceCenterFused;
	/* Zero-copy present: frames fetched by EXDMA straight from the CA
	 * surface, frames that fell back to the copy, and cache-clean time. */
	uint64_t      fCadenceZeroCopy, fCadenceZeroFallback, fCadenceZeroNs;
	uint64_t      fCadenceHwCompose, fCadenceHwFallback;
	bool          fPLJ110ZeroFrame;        /* this present did not copy */
	PLJ110Surface *fPLJ110ZeroSurf;        /* retained last zero-copy surface (canvas reseed) */
	PLJ110Surface *fPLJ110ZeroSurf1;       /* retained HWCOMPOSE layer1 */
	PLJ110Surface *fPLJ110ScanoutHold[2]; /* backing of the last EXDMA START */
	/* gpu-wait double buffer (plj110g bit 16): LK slot 2 as the second GUI buffer.
	 * Frames compose in the cached shadow and copy into the slot the panel is
	 * NOT fetching, so a copy no longer waits for the 7.8 ms DSI push. */
	IOMemoryDescriptor *fPLJ110Slot2Mem;
	IOMemoryMap  *fPLJ110Slot2Map;
	uint8_t      *fPLJ110Slot2;
	bool          fPLJ110Double, fPLJ110DoubleFrame;
	unsigned      fPLJ110PendSlot;
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	PLJ110Surface *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[PLJ110_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	bool          fPLJ110OwnerHeld;   /* display tick holds the GPU owner lock for this present */
	uint64_t      fPendSeq;       /* async present fence: GPU enqueue sequence at swap time */
	/* Async: newest swapped frame already known complete but superseded by a
	 * newer, still-rendering swap. Shown instead of waiting (66.txt: waiting
	 * for the newest frame starved the display). */
	uint8_t       fReady[PLJ110_FB_SWAP_REC_SIZE];
	bool          fReadyValid;
	PLJ110Surface *fReadyHold[4];
	uint64_t      fCadenceReady;
	/* rev252bo metrics (logging only): swap arrival time and GPU fence sequence
	 * of the pending/ready frame, per-window counters for PLJ110 METRICS. */
	uint64_t      fPendT, fReadyT, fReadySeq;
	uint64_t      fMetSwaps, fMetDropped, fMetPresents, fMetLatSum, fMetLatMax;
	uint64_t      fMetLatHist[6];
	uint64_t      fMetLastShownSeq;
 bool          fPLJ110SubmitPending, fPLJ110ObservePending;
 unsigned      fPLJ110RetryTicks, fPLJ110BusyTicks;
	/* topaz direct MDP scanout (VIG0 / CTL0 from TopazGpuW disp.c) */
	volatile uint32_t *fVig0;
	volatile uint32_t *fCtl0;
	volatile uint32_t *fIntf1;      /* INTF_1 (DSI0) timing engine: refresh diagnostics */
	uint32_t      fIntfFrames;
	uint64_t      fScanPhys;      /* what VIG0 currently fetches */
	uint32_t      fScanStride;
	uint32_t      fBootSrc, fBootStride;
	bool          directPresent(const uint8_t *rec);
	void          scanFrom(uint64_t pa, uint32_t stride);
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
	bool          fPowerOff;      /* RequestPowerChange(0) */
	uint32_t      fFadeStep;      /* fade-out steps done while off */
	/* topaz fade: cached copy of the last frame and a contiguous output frame */
	IOBufferMemoryDescriptor *fFadeOrig;
	/* kernel-drawn frames (console, fade) are double buffered like iOS's:
	 * built in the back buffer, then the MDP flips to it at vsync */
	IOBufferMemoryDescriptor *fFlip[2];
	uint64_t      fFlipPhys[2];
	uint32_t      fFlipIdx;
	bool          fConsShown;     /* console frames on the panel (no iOS frame yet) */
	void          flipFrom(const uint8_t *src, uint32_t srcStride);
	uint8_t      *backBuffer(void) { return (uint8_t *)fFlip[fFlipIdx ^ 1]->getBytesNoCopy(); }
	void          flipBack(void);
	IOBufferMemoryDescriptor *fCons;    /* console shadow frame (cached, contiguous) */
	uint64_t      fConsPhys;
	const uint8_t *fLastVA;       /* last directly scanned frame (panel window) */
	uint32_t      fLastStride;
	PLJ110Surface *fLastSurf;      /* keeps fLastVA alive */
	PLJ110Surface *fPendHold[4], *fShowHold[4], *fRetireHold[4];   /* in-use holds */
	/* PLJ110: cached shadow of the panel, used when upper layers must be blended
	 * so the write-combined panel mapping is never read back per pixel. */
	IOBufferMemoryDescriptor *fPLJ110Compose;
	bool          fPLJ110ComposeValid;  /* shadow holds what the panel shows */
	bool          fPLJ110Fill;        /* plj110_fill=1: native logical composition, physical panel output */
	IOBufferMemoryDescriptor *fPLJ110FillCanvas; /* retained 1254x2760 logical pixels */
	uint16_t      fPLJ110FillColumns[PLJ110_PANEL_W];
	uint16_t      fPLJ110FillRows[PLJ110_PANEL_H];
	struct plj110_fill_run fPLJ110FillRuns[PLJ110_FILL_MAX_RUNS];
	uint32_t      fPLJ110FillRunCount;
	bool          fPLJ110FillCanvasStale;
	bool          fPLJ110FillCanvasSeedable; /* stale canvas reseeds from shown slot */
	void          presentFill(const uint8_t *rec);
	void          fadeStep(const uint8_t *src, uint32_t srcStride, uint32_t step);

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	/* topaz panel brightness: DCS 0x51 over DSI0 (MakrSas/topaz-woa TopazGpuW disp.c) */
	volatile uint8_t *fDsi;
	IOBufferMemoryDescriptor *fDsiBuf;
	uint64_t      fDsiBufPhys;
	/* MT6789 (x676c) hardware DSI push */
	volatile uint32_t *fMtkDsi;
	volatile uint32_t *fMtkMutex;
	void          mtkDsiPush(void);
	IOLock       *fBlLock;
	uint32_t      fBlLevel;       /* panel DBV 1..0x7ff, kept while the display is off */
	uint32_t      fBlSent;        /* last level sent to the panel */
	thread_call_t fBlCall;        /* sends the latest level off backboardd's thread */
	static void   blWork(thread_call_param_t p0, thread_call_param_t p1);
	bool          dsiDcsLong(const uint8_t *payload, uint32_t len);
	bool          dsiSend(const uint8_t hdr[4], const uint8_t *payload, uint32_t len);
	void          setPanelOn(bool on);
	void          setPanelLevel(uint32_t level);
	bool          fPLJ110Bl;          /* PLJ110: DCS 0x51 through the inherited LK DSI */
	uint32_t      fPLJ110BlSent, fPLJ110BlBusy, fPLJ110BlFail;
	/* PLJ110 CoreBrightness path (AppleARMBacklight {brightness, FadePeriod}) */
	bool          fPLJ110BlDirect;    /* CoreBrightness drives "brightness"; nits path no longer moves the panel */
	uint32_t      fPLJ110BlFadeMs;    /* fade length of the newest request */
	uint32_t      fPLJ110BlGen;       /* bumped per request: a running fade restarts on the newest */
	uint32_t      fPLJ110BlRequests;
	void          plj110BacklightRequest(uint32_t level, uint32_t fadeMs);
	bool          blReady(void) const { return fDsi != NULL || fPLJ110Bl; }
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
};

/*
 * CoreBrightness (-[CBDisplayContaineriOS findBacklight]) matches
 * {IOPropertyMatch: {backlight-control: true}} and requires the class to
 * conform to AppleARMBacklight; without it there is no display module and
 * the brightness slider is dead. It then sets "brightness-nits" here
 * (SetBLDriverNitsValue) and IOMFBBrightnessLevel on the framebuffer.
 */
class AppleARMBacklight : public IOService {
	OSDeclareDefaultStructors(AppleARMBacklight);
public:
	AppleCLCD *fFB;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	/*
	 * CoreBrightness's display setup reads IODisplayParameters {brightness:
	 * {min,max,value}} from this service and gives up on the display without
	 * it (CoreBrightness 20H392 0x1af0d87b0 -> failure exit): no display module,
	 * no libEDR server, while QuartzCore (CADeviceHasBacklight from
	 * backlight-control) waits on that server every vsync - the rev250/252-plj110bl
	 * stall (25.txt: CA render thread in CA::EDRClient::client()). Same finding
	 * as UniXNU sheng int-236 (package/AppleARMBacklight.cpp).
	 */
	void publishLevel(uint32_t value, uint32_t min, uint32_t max);
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

/*
 * The graphics accelerator's service class. QuartzCore (CAMetalContextCreate,
 * once per process) polls IOServiceMatching("IOAcceleratorES") 300 times,
 * 100 ms apart, before it goes on: thirty seconds at every backboardd start.
 * One without MetalPluginName/MetalPluginClassName is found and then passed
 * over by Metal (MTLRegisterDevices), which leaves the renderers as they were.
 */
#include "PLJ110MetalPolicy.h"
extern "C" bool plj110_metal_discovery_ready(void);
extern "C" bool plj110_render_discovery_ready(void);
extern "C" const char *plj110_render_plugin_name(void);
class IOAcceleratorES : public IOService {
	OSDeclareDefaultStructors(IOAcceleratorES);
public:
 virtual OSPtr<OSObject> copyProperty(const char *key) const APPLE_KEXT_OVERRIDE {
  if(key&&plj110_board()&&(!strcmp(key,"MetalPluginName")||!strcmp(key,"MetalPluginClassName"))&&
     plj110_render_discovery_ready()) {
   char name[32]={0};proc_selfname(name,sizeof(name));
   const char *plugin=plj110_render_plugin_name();
   if(!plugin)return nullptr;
   const char *value=!strcmp(key,"MetalPluginName")?plugin:"PLJ110GeneralMetalFactory";
   IOLog("PLJ110 RENDER DISCOVERY: caller=%s property=%s value=%s native desktop Metal\n",name,key,value);
   return OSString::withCString(value);
  }

  if(key&&plj110_board()&&plj110_metal_discovery_ready()&&
     (!strcmp(key,"MetalPluginName")||!strcmp(key,"MetalPluginClassName"))) {
   char name[32]={0};(void)proc_selfname(name,sizeof(name));
   if(!plj110_metal_render_owner(name)) {
    IOLog("PLJ110 METAL DISCOVERY: property=%s caller=%s system-compute\n",key,name);
    return OSString::withCString(!strcmp(key,"MetalPluginName")?"PLJ110MetalCompute168":"PLJ110Device");
   }
  }
  return IOService::copyProperty(key);
 }
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

/*
 * PLJ110MaliUserClient for Mali-G57 Metal accelerator.
 * Handles IOServiceOpen from Metal.framework / QuartzCore and memory mapping.
 */
class PLJ110MaliUserClient : public IOUserClient {
	OSDeclareDefaultStructors(PLJ110MaliUserClient);
public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE {
		return kIOReturnSuccess;
	}
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE {
		if (memory == NULL) return kIOReturnBadArgument;
		*memory = NULL;
		if (!plj110_board_x676c()) return kIOReturnUnsupported;
		if (type == 0) {
			/* Type 0: Map ARM Mali-G57 physical MMIO registers (0x13000000, 64KB) */
			IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(0x13000000, 0x10000, kIODirectionInOut);
			if (desc != NULL) {
				*memory = desc;
				return kIOReturnSuccess;
			}
			return kIOReturnNoMemory;
		} else if (type == 1) {
			/* Type 1: Map shared command ringbuffer / job descriptors */
			IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
			    kernel_task, kIODirectionInOut, 1024 * 1024, page_size);
			if (buf != NULL) {
				*memory = buf;
				return kIOReturnSuccess;
			}
			return kIOReturnNoMemory;
		}
		return kIOReturnUnsupported;
	}
};

OSDefineMetaClassAndStructors(PLJ110MaliUserClient, IOUserClient);

/*
 * AppleM2ScalerCSCDriver service and user client.
 *
 * IOSurfaceAccelerator in userland matches "AppleM2ScalerCSCDriver" to perform
 * hardware image scaling / color space conversion. Providing this service
 * satisfies IOServiceMatching("AppleM2ScalerCSCDriver"), eliminating the
 * "IOServiceMatchingfailed for: AppleM2ScalerCSCDriver" log spam and enabling
 * clean fallback / progression of the CoreAnimation display pipeline.
 */
class AppleM2ScalerCSCDriver : public IOService {
	OSDeclareDefaultStructors(AppleM2ScalerCSCDriver);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleM2ScalerCSCDriver, IOService);


/*
 * CPU scaler for IOSurfaceAccelerator sel 1 (transform, 0x1b0-byte struct;
 * layout reversed from the 24A446 DSC, see NOTES): src/dst ids at +0x00/+0x04,
 * completion triple at +0x08, flags +0x20, srcRect fixed-point +0x28, src
 * dims +0x48, dstRect i32 +0x60, dst dims +0x70, shared events +0x78/+0x90,
 * CommApi array +0x110. Full-frame packed surfaces and same-range
 * two-plane NV12 use separate paths. Other shapes return
 * kIOReturnUnsupported so VideoToolbox falls back to its Metal path instead
 * of getting a silently untouched destination.
 */
static uint32_t plj110_scaler_u32(const uint8_t *b, uint32_t off) { uint32_t v; memcpy(&v, b + off, 4); return v; }
static uint64_t plj110_scaler_u64(const uint8_t *b, uint32_t off) { uint64_t v; memcpy(&v, b + off, 8); return v; }

// 24A446 FigM2MController reads the filter fields first and stops at the
// first absent key. Zero scale limits force BWPixelTransferNode through
// a 16x16 intermediate even at ordinary preview sizes.
static bool
plj110_scaler_caps(IOService *service)
{
	static const struct { const char *name; unsigned value; } caps[] = {
		{"IOSurfaceAcceleratorFilterHorizontalTapsCount", 2},
		{"IOSurfaceAcceleratorFilterVerticalTapsCount", 2},
		{"IOSurfaceAcceleratorFilterHorizontalPhasesCount", 256},
		{"IOSurfaceAcceleratorFilterVerticalPhasesCount", 256},
		{"IOSurfaceAcceleratorFilterCoefficientsPrePointBits", 2},
		{"IOSurfaceAcceleratorFilterCoefficientsPostPointBits", 8},
		{"IOSurfaceAcceleratorCapabilitiesMaxHUpscale", 8},
		{"IOSurfaceAcceleratorCapabilitiesMaxVUpscale", 8},
		{"IOSurfaceAcceleratorCapabilitiesMaxHDownscale", 8},
		{"IOSurfaceAcceleratorCapabilitiesMaxVDownscale", 8},
		{"IOSurfaceAcceleratorCapabilitiesSymmetricScaling", 0},
		{"IOSurfaceAcceleratorCapabilitiesMinSourceWidth", 2},
		{"IOSurfaceAcceleratorCapabilitiesMinSourceHeight", 2},
		{"IOSurfaceAcceleratorCapabilitiesMinDestWidth", 2},
		{"IOSurfaceAcceleratorCapabilitiesMinDestHeight", 2},
	};
	OSDictionary *dict = OSDictionary::withCapacity(sizeof(caps) / sizeof(caps[0]));
	if (!dict) return false;
	bool ok = true;
	for (const auto &entry : caps) {
		OSNumber *n = OSNumber::withNumber((unsigned long long)entry.value, 32);
		ok = n && dict->setObject(entry.name, n);
		OSSafeReleaseNULL(n);
		if (!ok) break;
	}
	ok = ok && service->setProperty("IOSurfaceAcceleratorCapabilitiesDict", dict);
	dict->release();
	return ok;
}

static bool
plj110_nv12_layout(const PLJ110Surface *s)
{
	if (s->planeCount != 2 || !s->width || !s->height || ((s->width | s->height) & 1)) return false;
	for (unsigned i = 0; i < 2; i++) {
		const auto &p = s->planes[i];
		if (p.width != (s->width >> i) || p.height != (s->height >> i) ||
		    p.elementWidth != 1 || p.elementHeight != 1 || p.bytesPerElement != (1u << i) ||
		    p.bytesPerRow < s->width || (uint64_t)p.bytesPerRow * p.height > p.size ||
		    (uint64_t)p.offset + p.size > s->allocSize) return false;
	}
	return (uint64_t)s->planes[0].offset + s->planes[0].size <= s->planes[1].offset;
}

// Pixel centres in the 16.16 source crop. The UV plane has half the
// dimensions on both axes; keep each interleaved chroma pair together.
static inline uint32_t
plj110_sample_coord(uint32_t pos, uint32_t count, uint64_t origin, uint64_t span,
    uint32_t limit, bool nearest)
{
	int64_t v = origin + ((2ull * pos + 1) * span) / (2 * count);
	if (nearest) v &= ~65535ll;
	else v -= 32768;
	return v < 0 ? 0 : v > ((int64_t)(limit - 1) << 16) ? (limit - 1) << 16 : (uint32_t)v;
}

static IOReturn
plj110_nv12_transform(PLJ110Surface *src, PLJ110Surface *dst, const uint8_t *buf, uint64_t flags)
{
	if (!plj110_nv12_layout(src) || !plj110_nv12_layout(dst) || src->memory == dst->memory)
		return kIOReturnUnsupported;
	uint64_t sx = plj110_scaler_u64(buf, 0x28), sy = plj110_scaler_u64(buf, 0x30);
	uint64_t sw = plj110_scaler_u64(buf, 0x38), sh = plj110_scaler_u64(buf, 0x40);
	const uint64_t w = (uint64_t)src->width << 16, h = (uint64_t)src->height << 16;
	if (!(sx | sy | sw | sh)) { sw = w; sh = h; }
	if (!sw || !sh || sw > w || sh > h || sx > w - sw || sy > h - sh) return kIOReturnUnsupported;
	const uint32_t dx = plj110_scaler_u32(buf, 0x60), dy = plj110_scaler_u32(buf, 0x64);
	uint32_t dw = plj110_scaler_u32(buf, 0x68), dh = plj110_scaler_u32(buf, 0x6c);
	if (!(dx | dy | dw | dh)) { dw = dst->width; dh = dst->height; }
	if (!dw || !dh || ((dx | dy | dw | dh) & 1) || dw > dst->width || dh > dst->height ||
	    dx > dst->width - dw || dy > dst->height - dh) return kIOReturnUnsupported;
	if (dw != dst->width || dh != dst->height) plj110_surface_cpu_acquire(dst);
	plj110_surface_cpu_acquire(src);
	const uint8_t *sp = (const uint8_t *)src->kernelAddress();
	uint8_t *dp = (uint8_t *)dst->kernelAddress();
	if (!sp || !dp || sp == dp) return kIOReturnUnsupported;
	const bool rotate = (flags & 4) != 0, nearest = (flags & 128) != 0;
	for (unsigned i = 0; i < 2; i++) {
		const auto &a = src->planes[i], &b = dst->planes[i];
		const unsigned step = 1u << i;
		const uint8_t *base = sp + a.offset;
		const unsigned cols = dw >> i, rows = dh >> i;
		const uint64_t psx = sx >> i, psy = sy >> i, psw = sw >> i, psh = sh >> i;
		// In NV12 both planes advance dx bytes for dx luma pixels.
		if ((flags & (1ull << 30)) && (dw != dst->width || dh != dst->height))
			for (unsigned r = 0; r < b.height; ++r)
				memset(dp + b.offset + (uint64_t)r * b.bytesPerRow, 0, dst->width);
		// Fast 1:1 integer-aligned copy/crop (no flip/rotate, 1x scale, whole-pixel origin).
		if (!(flags & 7) && ((psx | psy | psw | psh) & 0xffffull) == 0 &&
		    (psw >> 16) == cols && (psh >> 16) == rows) {
			const uint64_t src_x_bytes = (psx >> 16) * step;
			const uint64_t src_y0 = psy >> 16;
			for (unsigned y = 0; y < rows; y++) {
				uint8_t *out = dp + b.offset + (uint64_t)(y + (dy >> i)) * b.bytesPerRow + dx;
				memcpy(out, base + (src_y0 + y) * a.bytesPerRow + src_x_bytes, cols * step);
			}
			continue;
		}
		// Fast non-rotated path: hoist Y coordinate per row and step X without per-pixel division.
		if (!rotate) {
			const uint64_t x_step = psw / cols;
			const uint64_t x_rem = psw % cols;
			const uint32_t x_max = (a.width - 1) << 16;
			const bool flip_x = (flags & 1) != 0, flip_y = (flags & 2) != 0;
			for (unsigned y = 0; y < rows; y++) {
				uint8_t *out = dp + b.offset + (uint64_t)(y + (dy >> i)) * b.bytesPerRow + dx;
				const unsigned v = flip_y ? rows - 1 - y : y;
				const unsigned fy = plj110_sample_coord(v, rows, psy, psh, a.height, nearest);
				const unsigned iy = fy >> 16, ty = (fy >> 8) & 255;
				const uint8_t *row0 = base + (uint64_t)iy * a.bytesPerRow;
				const uint8_t *row1 = row0 + (ty ? a.bytesPerRow : 0);
				const unsigned wy0 = 256 - ty, wy1 = ty;
				// Accumulate 2*u*psw + psw = (2*u+1)*psw via incremental quotient/remainder.
				uint64_t q = psx + psw / (2 * cols);
				uint64_t r = psw % (2 * cols);
				const uint64_t denom = 2 * (uint64_t)cols;
				for (unsigned x = 0; x < cols; x++) {
					uint8_t *dst_px = out + (size_t)(flip_x ? cols - 1 - x : x) * step;
					int64_t fx_s = (int64_t)q;
					if (nearest) fx_s &= ~65535ll;
					else fx_s -= 32768;
					const unsigned fx = fx_s < 0 ? 0 : fx_s > (int64_t)x_max ? x_max : (uint32_t)fx_s;
					const unsigned ix = fx >> 16, tx = (fx >> 8) & 255;
					const unsigned off0 = ix * step;
					const unsigned off1 = off0 + (tx ? step : 0);
					const unsigned wx0 = 256 - tx, wx1 = tx;
					if (step == 1) {
						unsigned top = row0[off0] * wx0 + row0[off1] * wx1;
						unsigned bot = row1[off0] * wx0 + row1[off1] * wx1;
						dst_px[0] = (uint8_t)((top * wy0 + bot * wy1 + 32768) >> 16);
					} else {
						unsigned top0 = row0[off0] * wx0 + row0[off1] * wx1;
						unsigned bot0 = row1[off0] * wx0 + row1[off1] * wx1;
						dst_px[0] = (uint8_t)((top0 * wy0 + bot0 * wy1 + 32768) >> 16);
						unsigned top1 = row0[off0 + 1] * wx0 + row0[off1 + 1] * wx1;
						unsigned bot1 = row1[off0 + 1] * wx0 + row1[off1 + 1] * wx1;
						dst_px[1] = (uint8_t)((top1 * wy0 + bot1 * wy1 + 32768) >> 16);
					}
					q += x_step;
					r += 2 * x_rem;
					if (r >= denom) { q++; r -= denom; }
				}
			}
			continue;
		}
		for (unsigned y = 0; y < rows; y++) {
			uint8_t *out = dp + b.offset + (uint64_t)(y + (dy >> i)) * b.bytesPerRow + dx;
			const unsigned v = (flags & 2) ? rows - 1 - y : y;
			const unsigned fx = plj110_sample_coord(v, rows, psx, psw, a.width, nearest);
			const unsigned ix = fx >> 16, tx = (fx >> 8) & 255;
			const unsigned right = tx ? step : 0;
			const unsigned wx0 = 256 - tx, wx1 = tx;
			for (unsigned x = 0; x < cols; x++, out += step) {
				const unsigned u = (flags & 1) ? cols - 1 - x : x;
				const unsigned fy = plj110_sample_coord(cols - 1 - u, cols, psy, psh, a.height, nearest);
				const unsigned iy = fy >> 16, ty = (fy >> 8) & 255;
				const uint8_t *p = base + (uint64_t)iy * a.bytesPerRow + ix * step;
				const unsigned below = ty ? a.bytesPerRow : 0;
				const unsigned wy0 = 256 - ty, wy1 = ty;
				for (unsigned c = 0; c < step; c++) {
					unsigned top = p[c] * wx0 + p[right + c] * wx1;
					unsigned bot = p[below + c] * wx0 + p[below + right + c] * wx1;
					out[c] = (uint8_t)((top * wy0 + bot * wy1 + 32768) >> 16);
				}
			}
		}
	}
	plj110_surface_cpu_wrote(dst);
	return kIOReturnSuccess;
}

static IOReturn
plj110_scaler_transform(IOExternalMethodArguments *args)
{
	uint8_t buf[0x1b0];
	uint32_t len = args->structureInputDescriptor != NULL
	    ? (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
	if (len != sizeof(buf)) {
		return kIOReturnUnsupported;
	}
	if (args->structureInputDescriptor != NULL) {
		IOMemoryDescriptor *in = args->structureInputDescriptor;
		if (in->prepare() != kIOReturnSuccess) return kIOReturnUnsupported;
		IOByteCount read = in->readBytes(0, buf, sizeof(buf));
		IOReturn done = in->complete();
		if (read != sizeof(buf) || done != kIOReturnSuccess) return kIOReturnUnsupported;
	} else if (args->structureInput != NULL) {
		memcpy(buf, args->structureInput, sizeof(buf));
	} else {
		return kIOReturnUnsupported;
	}
	const uint32_t srcID = plj110_scaler_u32(buf, 0x00), dstID = plj110_scaler_u32(buf, 0x04);
	const uint64_t flags = plj110_scaler_u64(buf, 0x20);
	/* Allowed: nearest(7) opt-out-clip(8) lock-in-scaler(9) skip-async(10)
	 * fix-upscaling(12) dither(13-14) pixel-averaging(32). */
	const uint64_t allowed = (1ull << 7) | (1ull << 8) | (1ull << 9) | (1ull << 10) |
	    (1ull << 12) | (3ull << 13) | (1ull << 32);
	static unsigned logged;
	static unsigned previewLogs;
	if (logged++ < 16 || ((plj110_scaler_u32(buf, 0x68) >= 640 || plj110_scaler_u32(buf, 0x68) == 16) &&
	    previewLogs++ < 24)) {
		IOLog("PLJ110 SCALER: transform src %u dst %u flags %#llx srcRect %llu,%llu %llux%llu dstRect %d,%d %dx%d cb %#llx\n",
		    srcID, dstID, flags,
		    plj110_scaler_u64(buf, 0x28), plj110_scaler_u64(buf, 0x30),
		    plj110_scaler_u64(buf, 0x38), plj110_scaler_u64(buf, 0x40),
		    (int32_t)plj110_scaler_u32(buf, 0x60), (int32_t)plj110_scaler_u32(buf, 0x64),
		    (int32_t)plj110_scaler_u32(buf, 0x68), (int32_t)plj110_scaler_u32(buf, 0x6c),
		    plj110_scaler_u64(buf, 0x10));
	}
	const uint64_t nvExtras = 7ull | (1ull << 30) | (1ull << 51);
	if (flags & ~(allowed | nvExtras)) return kIOReturnUnsupported;
	/* Completion callback via notification port is not implemented; refuse
	 * unless the caller said to skip it, so it takes its fallback. */
	if (plj110_scaler_u64(buf, 0x10) != 0 && !(flags & (1ull << 10))) return kIOReturnUnsupported;
	if (plj110_scaler_u32(buf, 0x78) != 0 || plj110_scaler_u32(buf, 0x90) != 0) return kIOReturnUnsupported;
	for (uint32_t off = 0x110; off < sizeof(buf); off += 8) {
		if (plj110_scaler_u64(buf, off) != 0) return kIOReturnUnsupported;   /* CommApi */
	}
	PLJ110Surface *src = plj110_surface_copy(srcID);
	PLJ110Surface *dst = plj110_surface_copy(dstID);
	IOReturn ret = kIOReturnUnsupported;
	if (src == NULL || dst == NULL || src == dst) goto out;
	/* Declared dims, when present, must match the surfaces. */
	if ((plj110_scaler_u32(buf, 0x48) != 0 && plj110_scaler_u32(buf, 0x48) != src->width) ||
	    (plj110_scaler_u32(buf, 0x4c) != 0 && plj110_scaler_u32(buf, 0x4c) != src->height) ||
	    (plj110_scaler_u32(buf, 0x70) != 0 && plj110_scaler_u32(buf, 0x70) != dst->width) ||
	    (plj110_scaler_u32(buf, 0x74) != 0 && plj110_scaler_u32(buf, 0x74) != dst->height)) goto out;
	if ((src->pixelFormat == 0x34323076 || src->pixelFormat == 0x34323066) &&
	    src->pixelFormat == dst->pixelFormat) {
		ret = plj110_nv12_transform(src, dst, buf, flags);
		static unsigned nvLogged;
		if (nvLogged++ < 16)
			IOLog("PLJ110 SCALER: NV12 %u %ux%u -> %u %ux%u flags=%#llx ret=%#x\n",
			    srcID, src->width, src->height, dstID, dst->width, dst->height, flags, ret);
		goto out;
	}
	if (flags & ~allowed) goto out;
	if (src->pixelFormat != dst->pixelFormat || src->bytesPerElement != 4 || dst->bytesPerElement != 4 ||
	    src->elementWidth != 1 || src->elementHeight != 1 || dst->elementWidth != 1 || dst->elementHeight != 1 ||
	    src->planeCount > 1 || dst->planeCount > 1 || src->width == 0 || src->height == 0 ||
	    dst->width == 0 || dst->height == 0) goto out;
	/* Full-frame rects only: zero rect, or exactly the surface. srcRect is
	 * 16.16 fixed point (sub-pixel bits in the low half are refused). */
	{
		const uint64_t sx = plj110_scaler_u64(buf, 0x28), sy = plj110_scaler_u64(buf, 0x30);
		const uint64_t sw = plj110_scaler_u64(buf, 0x38), sh = plj110_scaler_u64(buf, 0x40);
		const bool srcZero = sx == 0 && sy == 0 && sw == 0 && sh == 0;
		const bool srcFull = sx == 0 && sy == 0 && sw == ((uint64_t)src->width << 16) && sh == ((uint64_t)src->height << 16);
		const int32_t dx = (int32_t)plj110_scaler_u32(buf, 0x60), dy = (int32_t)plj110_scaler_u32(buf, 0x64);
		const int32_t dw = (int32_t)plj110_scaler_u32(buf, 0x68), dh = (int32_t)plj110_scaler_u32(buf, 0x6c);
		const bool dstZero = dx == 0 && dy == 0 && dw == 0 && dh == 0;
		const bool dstFull = dx == 0 && dy == 0 && dw == (int32_t)dst->width && dh == (int32_t)dst->height;
		if ((!srcZero && !srcFull) || (!dstZero && !dstFull)) goto out;
	}
	{
		plj110_surface_cpu_acquire(src);
		const uint8_t *sp = (const uint8_t *)src->kernelAddress();
		uint8_t *dp = (uint8_t *)dst->kernelAddress();
		if (sp == NULL || dp == NULL) goto out;
		sp += src->offset;
		dp += dst->offset;
		const bool nearest = (flags & (1ull << 7)) != 0;
		for (uint32_t y = 0; y < dst->height; ++y) {
			uint8_t *drow = dp + (uint64_t)y * dst->bytesPerRow;
			/* Centre-aligned source coordinate, 16.16 fixed point. */
			const uint64_t fy = ((uint64_t)(2 * y + 1) * src->height << 15) / dst->height;
			for (uint32_t x = 0; x < dst->width; ++x) {
				const uint64_t fx = ((uint64_t)(2 * x + 1) * src->width << 15) / dst->width;
				uint8_t *d = drow + (uint64_t)x * 4;
				if (nearest || (src->width == dst->width && src->height == dst->height)) {
					uint32_t sxp = (uint32_t)(fx >> 16), syp = (uint32_t)(fy >> 16);
					if (sxp >= src->width) sxp = src->width - 1;
					if (syp >= src->height) syp = src->height - 1;
					memcpy(d, sp + (uint64_t)syp * src->bytesPerRow + (uint64_t)sxp * 4, 4);
					continue;
				}
				/* Bilinear, weights in 1/256. */
				int64_t gx = (int64_t)fx - 0x8000, gy = (int64_t)fy - 0x8000;
				int32_t x0 = (int32_t)(gx >> 16), y0 = (int32_t)(gy >> 16);
				const uint32_t tx = (uint32_t)((gx & 0xffff) >> 8), ty = (uint32_t)((gy & 0xffff) >> 8);
				if (x0 < 0) x0 = 0;
				if (y0 < 0) y0 = 0;
				uint32_t x1 = (uint32_t)x0 + 1, y1 = (uint32_t)y0 + 1;
				if (x1 >= src->width) x1 = src->width - 1;
				if (y1 >= src->height) y1 = src->height - 1;
				const uint8_t *p00 = sp + (uint64_t)y0 * src->bytesPerRow + (uint64_t)x0 * 4;
				const uint8_t *p10 = sp + (uint64_t)y0 * src->bytesPerRow + (uint64_t)x1 * 4;
				const uint8_t *p01 = sp + (uint64_t)y1 * src->bytesPerRow + (uint64_t)x0 * 4;
				const uint8_t *p11 = sp + (uint64_t)y1 * src->bytesPerRow + (uint64_t)x1 * 4;
				for (int c = 0; c < 4; ++c) {
					const uint32_t top = p00[c] * (256 - tx) + p10[c] * tx;
					const uint32_t bot = p01[c] * (256 - tx) + p11[c] * tx;
					d[c] = (uint8_t)((top * (256 - ty) + bot * ty + 32768) >> 16);
				}
			}
		}
		plj110_surface_cpu_wrote(dst);
		ret = kIOReturnSuccess;
	}
out:
	OSSafeReleaseNULL(src);
	OSSafeReleaseNULL(dst);
	return ret;
}

class AppleM2ScalerCSCDriverUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleM2ScalerCSCDriverUserClient);
public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE {
		/*
		 * Reporting success without writing made every
		 * IOSurfaceAccelerator transfer "complete" with the destination
		 * untouched (blank or stale surfaces). Refuse instead so callers take
		 * their failure/fallback path. plj110_scaler_stub=1 restores the old
		 * always-success behaviour.
		 */
		static int stub = -1;
		if (stub < 0) {
			int arg = 0;
			PE_parse_boot_argn("plj110_scaler_stub", &arg, sizeof(arg));
			stub = arg != 0 || !plj110_board();  /* other boards keep the stub */
		}
		/* Selector 10 is the accelerator credit/client-info setup (24-byte
		 * struct, sent right after open by backboardd/SpringBoard/VT). It
		 * carries no pixels; accepting it stops every accelerator creation
		 * from starting with a failure. Transform (sel 1) goes to the CPU scaler above; shapes it does
		 * not accept still refuse so VT falls back to Metal. */
		if (selector == 10 && args->structureInputSize == 24) {
			return kIOReturnSuccess;
		}
		if (selector == 1 && plj110_board() && !stub) {
			return plj110_scaler_transform(args);
		}
		static unsigned logged;
		if (plj110_board() && logged++ < 16) {
			IOLog("PLJ110 SCALER: sel %u in %u/%u out %u/%u -> %s\n", selector,
			    args->scalarInputCount, args->structureInputSize,
			    args->scalarOutputCount, args->structureOutputSize,
			    stub ? "success (stub)" : "unsupported");
		}
		return stub ? kIOReturnSuccess : kIOReturnUnsupported;
	}
};

OSDefineMetaClassAndStructors(AppleM2ScalerCSCDriverUserClient, IOUserClient);

bool
AppleM2ScalerCSCDriver::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	if (plj110_board() && !plj110_scaler_caps(this)) return false;
	setProperty(kIOUserClientClassKey, "AppleM2ScalerCSCDriverUserClient");
	registerService();
	IOLog("PLJ110 SCALER: AppleM2ScalerCSCDriver registered\n");
	return true;
}
OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

/* Root diagnostics only. The handler publishes a request and wakes the display
 * workloop; all transfer and slot state is changed from that workloop. */
static AppleCLCD *sPLJ110DisplayModeFB;
static volatile uint32_t sPLJ110DisplayModeRequest = UINT32_MAX;
static volatile uint32_t sPLJ110DisplayModeActive;
static AppleCLCD *sPLJ110FillLayoutFB;
static volatile uint32_t sPLJ110FillLayoutRequest = UINT32_MAX;
static volatile uint32_t sPLJ110FillLayoutActive = UINT32_MAX;

extern "C" uint32_t
plj110_fill_layout_get(void)
{
	uint32_t layout = __atomic_load_n(&sPLJ110FillLayoutActive, __ATOMIC_ACQUIRE);
	if (layout == UINT32_MAX)
		layout = plj110_arg("plj110_fill_layout", PLJ110_FILL_LAYOUT_CENTER) ==
		    PLJ110_FILL_LAYOUT_STRETCH ? PLJ110_FILL_LAYOUT_STRETCH :
		    PLJ110_FILL_LAYOUT_CENTER;
	return layout;
}

static int
sysctl_plj110_fill_layout SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = (int)plj110_fill_layout_get();
	int error = sysctl_handle_int(oidp, &value, 0, req);
	if (error || !req->newptr) {
		return error;
	}
	if (value < PLJ110_FILL_LAYOUT_STRETCH || value >= PLJ110_FILL_LAYOUT_COUNT) {
		return EINVAL;
	}
	__atomic_store_n(&sPLJ110FillLayoutRequest, (uint32_t)value, __ATOMIC_RELEASE);
	if (sPLJ110FillLayoutFB != NULL) {
		sPLJ110FillLayoutFB->plj110ModeTimerArm();
	}
	return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, plj110_fill_layout,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_plj110_fill_layout, "I",
    "PLJ110 display: 0 stretch 1254x2760, 1 native edge-clamped 1254x2760");

static int sPLJ110FillFused = 1;

static int
sysctl_plj110_fill_fused SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = __atomic_load_n(&sPLJ110FillFused, __ATOMIC_RELAXED);
	int error = sysctl_handle_int(oidp, &value, 0, req);
	if (error || !req->newptr) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	__atomic_store_n(&sPLJ110FillFused, value, __ATOMIC_RELAXED);
	return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, plj110_fill_fused,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_plj110_fill_fused, "I",
    "PLJ110 fused fullscreen copy in the centre layout");

static int
sysctl_plj110_display_mode SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = (int)__atomic_load_n(&sPLJ110DisplayModeActive, __ATOMIC_ACQUIRE);
	int error = sysctl_handle_int(oidp, &value, 0, req);
	if (error || !req->newptr) {
		return error;
	}
	if (value < PLJ110_DISPLAY_MODE_GLOBAL_CPU || value >= PLJ110_DISPLAY_MODE_COUNT) {
		return EINVAL;
	}
	/* Modes 2 and later need a GPU scale/crop path this boot does not have. */
	if (value > PLJ110_DISPLAY_MODE_PRODUCER_CPU) {
		return EOPNOTSUPP;
	}
	/* Mode 1 samples the global async FIFO sequence at SwapEnd. Without that
	 * FIFO there is no per-frame producer token to compare. */
	if (value == PLJ110_DISPLAY_MODE_PRODUCER_CPU && !plj110_render_async_on()) {
		return ENODEV;
	}
	__atomic_store_n(&sPLJ110DisplayModeRequest, (uint32_t)value, __ATOMIC_RELEASE);
	if (sPLJ110DisplayModeFB != NULL) {
		sPLJ110DisplayModeFB->plj110ModeTimerArm();
	}
	return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, plj110_display_mode,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_plj110_display_mode, "I",
    "PLJ110 display path: 0 global-FIFO CPU, 1 producer-fence CPU");

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	io_user_reference_t fFunc[PLJ110_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[PLJ110_FB_NOTIFY_TYPES];

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	if (plj110_board_qcom()) {
		topaz_modem_init();
	}
	plj110_busy_init();
	PE_current_console(&video);
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
	if (plj110_board() && (video.v_baseAddr != 0xfc910000ULL ||
	    video.v_width != 1256 || video.v_height != 2760 || video.v_rowBytes != 5120)) {
		IOLog("PLJ110 FB: invalid PLJ110 boot framebuffer\n");
		return false;
	}
	if (!plj110_fb_layout_valid(video.v_baseAddr, UINT64_MAX, video.v_width,
	    video.v_height, video.v_rowBytes)) {
		IOLog("PLJ110 FB: no valid boot framebuffer\n");
		return false;
	}
	int native = 0;
	PE_parse_boot_argn("plj110fb_native", &native, sizeof(native));
	fPLJ110Fill = false;
	fLogicalW = fWidth;
	fLogicalH = fHeight;
	if (!native && fWidth <= PLJ110_FB_LOGICAL_W && fHeight <= PLJ110_FB_LOGICAL_H) {
		fLogicalW = PLJ110_FB_LOGICAL_W;
		fLogicalH = PLJ110_FB_LOGICAL_H;
	}
	/* PLJ110: present 1254x2760 (418x920 pt @3x) so CoreAnimation rasterises on
	 * the panel grid. Must equal the ADT disp0 canvas (plj110/tools/mkadt.py
	 * CANVAS_*) and PLJ110HID's mapping. The 20H392 PHUIConfiguration switch
	 * has no 2760 arm, so the UI bridge forces D22 style 4. The default
	 * layout copies 1:1 and edge-clamps the two outer columns. Layout 0 uses
	 * pixel-centre mapping on the same canvas. */
	if (plj110_board()) {
		fPLJ110Fill = plj110_arg("plj110_fill", 0) == 1;
		fLogicalW = fPLJ110Fill ? PLJ110_CANVAS_W : PLJ110_D22_CANVAS_W;
		fLogicalH = fPLJ110Fill ? PLJ110_CANVAS_H : PLJ110_D22_CANVAS_H;
		__atomic_store_n(&sPLJ110FillLayoutActive,
		    fPLJ110Fill ? plj110_fill_layout_get() : PLJ110_FILL_LAYOUT_STRETCH,
		    __ATOMIC_RELEASE);
		if (fPLJ110Fill) {
			fPLJ110FillCanvas = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
			    kIODirectionInOut, (vm_size_t)fRowBytes * fLogicalH, page_size);
			if (fPLJ110FillCanvas == NULL || fPLJ110FillCanvas->getBytesNoCopy() == NULL) {
				IOLog("PLJ110 DISPLAY FILL: logical canvas allocation failed;startup refused (no mismatched HID fallback)\n");
				OSSafeReleaseNULL(fPLJ110FillCanvas);
				return false;
			}
			bzero(fPLJ110FillCanvas->getBytesNoCopy(), (size_t)fRowBytes * fLogicalH);
			plj110_fill_columns(fPLJ110FillColumns);
			plj110_fill_rows(fPLJ110FillRows);
			fPLJ110FillRunCount = plj110_fill_build_runs(fPLJ110FillColumns, fPLJ110FillRuns);
			fPLJ110FillCanvasStale = false;
			fPLJ110FillCanvasSeedable = false;
		}
	}
	/* Legacy panel window offset, rounded down to a 16-byte MDP address. */
	fOffX = fPLJ110Fill ? 0 : ((int32_t)(fLogicalW - fWidth) / 2) & ~3;
	fOffY = fPLJ110Fill ? 0 : (int32_t)(fLogicalH - fHeight) / 2;
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	fSurface = plj110_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes, PLJ110_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? fSurface->kernelAddress() : 0;
	int plj110_render = 0;
	if (plj110_board() && ((plj110_render = plj110_arg("plj110_metal_render", 1)) == 1 || fPLJ110Fill) && fSurface != NULL && fPixels != 0) {
		PLJ110Surface *target = plj110_surface_create_buffer(fPLJ110Fill ? fLogicalW : fWidth,
		    fPLJ110Fill ? fLogicalH : fHeight, fRowBytes, PLJ110_FB_FORMAT_BGRA);
		uintptr_t targetPixels = target != NULL ? target->kernelAddress() : 0;
		if (targetPixels != 0) {
			if (fPLJ110Fill) bzero((void *)targetPixels, (size_t)fRowBytes * fLogicalH);
			else memcpy((void *)targetPixels, (const void *)fPixels, (size_t)fRowBytes * fHeight);
			/* The published physical surface remains retained by the ID table,
			 * keeping the panel CPU mapping alive; fPixels remains scanout. */
			fSurface->release(); fSurface = target;
			IOLog("PLJ110 RENDER DISPLAY: RAM default surface %u; panel copied through existing LK path, no GPU panel mapping\n", fSurface->id);
		} else {
			OSSafeReleaseNULL(target);
			IOLog("PLJ110 RENDER DISPLAY: RAM surface allocation failed; framebuffer setup refused\n");
			fPixels = 0;
		}
	}

	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("PLJ110 FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("PLJ110 FB: no vsync timer\n");
		return false;
	}
	if (plj110_board()) {
		fPLJ110SubmitPending=fPLJ110ObservePending=false;
		fPLJ110ModeRequest = UINT32_MAX;
		bzero(fPendProducerSeq, sizeof(fPendProducerSeq));
		bzero(fReadyProducerSeq, sizeof(fReadyProducerSeq));
		/* Producer fence by default: mode 0 waits for the global FIFO
		 * watermark sampled at SwapEnd, so unrelated jobs queued before
		 * the swap defer the present (gpu_defer 120-183/2s, 23-47fps in
		 * the 2026-12-17 lock-screen scroll log). Every fence path below
		 * already gates on plj110_render_async_on(), which is still off
		 * at FB init, so defaulting to mode 1 here is safe; the sysctl
		 * can still switch back to mode 0 at runtime. */
		plj110_display_switch_init(&fPLJ110Mode, PLJ110_DISPLAY_MODE_PRODUCER_CPU);
		__atomic_store_n(&sPLJ110DisplayModeActive, PLJ110_DISPLAY_MODE_PRODUCER_CPU, __ATOMIC_RELEASE);
		fPLJ110PresentTimer=IOTimerEventSource::timerEventSource(this,&AppleCLCD::plj110PresentFired);
		if(!fPLJ110PresentTimer || fWorkLoop->addEventSource(fPLJ110PresentTimer)!=kIOReturnSuccess) {
			IOLog("PLJ110 DISPLAY: no asynchronous TE timer;setup refused\n");return false;
		}
		fPLJ110ModeTimer=IOTimerEventSource::timerEventSource(this,&AppleCLCD::plj110ModeFired);
		if(!fPLJ110ModeTimer || fWorkLoop->addEventSource(fPLJ110ModeTimer)!=kIOReturnSuccess) {
			OSSafeReleaseNULL(fPLJ110ModeTimer);
			IOLog("PLJ110 DISPLAY MODE: no switch timer; debug.plj110_display_mode stays mode 0\n");
		} else {
			sPLJ110DisplayModeFB=this;
			sPLJ110FillLayoutFB=this;
		}
		plj110GpuWaitSetup();
	}
	/*
	 * Qualcomm MDP/DSI0 (SM6225). x676c: MediaTek DSI0 and DISP_MUTEX0.
	 */
	if (plj110_board_x676c()) {
		fMtkDsi = (volatile uint32_t *)ml_io_map(0x14013000, 0x1000);
		fMtkMutex = (volatile uint32_t *)ml_io_map(0x14001000, 0x1000);
		sMtkDsi = fMtkDsi;
		sMtkMutex = fMtkMutex;
		IOLog("PLJ110 FB: MT6789 DSI0 (0x14013000) and MUTEX0 (0x14001000) mapped for HW scanout\n");
	} else if (plj110_board_qcom()) {
		fVig0 = (volatile uint32_t *)ml_io_map(0x05e05000, 0x1000);
		fCtl0 = (volatile uint32_t *)ml_io_map(0x05e02000, 0x1000);
		fDsi = (volatile uint8_t *)ml_io_map(0x05e94000, 0x1000);
	}
	fDsiBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous, page_size, 0x00000000fffff000ull);
	fDsiBufPhys = fDsiBuf ? fDsiBuf->getPhysicalSegment(0, NULL, kIOMemoryMapperNone) : 0;
	fBlLock = IOLockAlloc();
	fBlLevel = 0x133;                       /* panel init level (stock DT) */
	fBlSent = ~0u;
	fBlCall = thread_call_allocate(&AppleCLCD::blWork, this);
	fPLJ110Bl = plj110_board() && plj110_lk_gui_busy() >= 0;
	fPLJ110BlSent = fPLJ110BlBusy = fPLJ110BlFail = 0;
	fPLJ110BlDirect = false;
	fPLJ110BlFadeMs = fPLJ110BlGen = fPLJ110BlRequests = 0;
	if (fPLJ110Bl) {
		fBlLevel = PLJ110_BL_DBV_DEFAULT;
		IOLog("PLJ110 BL: DCS 0x51 via inherited LK DSI0 (0x3e730000), LP long write, DBV %u..%u\n",
		    PLJ110_BL_DBV_MIN, PLJ110_BL_DBV_MAX);
	} else if (plj110_board()) {
		IOLog("PLJ110 BL: LK DSI path not active; no backlight service\n");
	}
	if (blReady()) {
		if (fDsi != NULL) {
			IOLog("PLJ110 FB: DSI0 ctrl %#x, brightness via DCS 0x51\n", *(volatile uint32_t *)(fDsi + 0x004));
		}
		/*
		 * topaz: off unless plj110bl=1 (CoreBrightness digital dimming was too
		 * costly for the CPU renderer). PLJ110: on by default since rev252b
		 * (user-verified 2026-11-04: slider and fade work): the rev250/252-plj110bl stall was the missing
		 * IODisplayParameters, see AppleARMBacklight. plj110bl=0 turns it off;
		 * bare plj110bl now only starts the thread sampler.
		 */
		uint32_t blOn = fPLJ110Bl ? 1 : 0;
		(void)PE_parse_boot_argn("plj110bl", &blOn, sizeof(blOn));
		AppleARMBacklight *bl = blOn ? OSTypeAlloc(AppleARMBacklight) : NULL;
		if (fDsi != NULL || bl != NULL) {
			setProperty("IOMFBBrightnessLevel", (unsigned long long)(200u << 16), 32);
		}
		if (bl != NULL && bl->init()) {
			bl->fFB = this;
			bl->setProperty("backlight-control", true);
			bl->setProperty("brightness-nits", (unsigned long long)200, 32);
			bl->setProperty("max-nits", (unsigned long long)PLJ110_FB_MAX_NITS, 32);
			if (fPLJ110Bl) {
				/* CoreBrightness level == panel DBV (0x51); 3515 = DT normal max */
				bl->publishLevel(fBlLevel, 0, PLJ110_BL_DBV_MAX);
				bl->setProperty("VendorID", (unsigned long long)PLJ110_DISPLAY_VENDOR_ID, 32);
				bl->setProperty("ProductID", (unsigned long long)PLJ110_DISPLAY_PRODUCT_ID, 32);
				bl->setProperty("kUSBContainerID", PLJ110_DISPLAY_CONTAINER_ID);
			} else {
				bl->publishLevel(fBlLevel, 0, 0x7ff);
			}
#if VERSION_MAJOR >= 24
			/*
			 * iOS 27 (CoreBrightness 24A446, CBBacklightNode
			 * getBacklightCalibrationParser: at 0x22aab21a4) reads
			 * backlight-calibration-parameters {lMax,lMid,lMin}{Product,Panel}
			 * as 16.16 nits. Without it the Display init falls back to defaults
			 * and then indexes a curve table that is still NULL: backboardd
			 * SIGSEGV at 0x22aac75a4 every start (r34). Values mirror that
			 * fallback with max raised to the panel's PLJ110_FB_MAX_NITS.
			 */
			{
				static const struct { const char *key; uint32_t nits; } cal[] = {
					{ "lMaxProduct", PLJ110_FB_MAX_NITS }, { "lMidProduct", 140 }, { "lMinProduct", 5 },
					{ "lMaxPanel", PLJ110_FB_MAX_NITS },   { "lMidPanel", 140 },   { "lMinPanel", 5 },
				};
				OSDictionary *d = OSDictionary::withCapacity(6);
				for (unsigned i = 0; d != NULL && i < sizeof(cal) / sizeof(cal[0]); i++) {
					OSNumber *n = OSNumber::withNumber((unsigned long long)cal[i].nits << 16, 32);
					if (n != NULL) {
						d->setObject(cal[i].key, n);
						n->release();
					}
				}
				if (d != NULL) {
					bl->setProperty("backlight-calibration-parameters", d);
					d->release();
				}
				/*
				 * Next hard requirement of the same init (r35): without
				 * -[CBBacklightNode copyMarketingTable] DisplayCreate returns
				 * NULL and CBDisplayModule's failure path crashes in dealloc.
				 * Raw little-endian int32 16.16 nits at equally spaced slider
				 * positions (parser at 0x22aa6c038). The middle entry is lMid
				 * and the ends are lMin/lMax; each half is geometric. These set
				 * the slider scale, the panel luminance is not measured.
				 * LmaxProduct (4 bytes, 16.16) and LmidProduct/LminProduct (nits)
				 * are BrightnessControl's; same set as UniXNU sheng on 24A446.
				 */
				static const uint32_t curve[] = { /* millinits */
					5000, 7583, 11501, 17443, 26458, 40130, 60867, 92319, 140000,
					164147, 192459, 225654, 264575, 310210, 363715, 426448, 500000,
				};
				static_assert(PLJ110_FB_MAX_NITS == 500, "curve ends at PLJ110_FB_MAX_NITS");
				int32_t table[sizeof(curve) / sizeof(curve[0])];
				for (unsigned i = 0; i < sizeof(curve) / sizeof(curve[0]); i++) {
					table[i] = (int32_t)(((uint64_t)curve[i] << 16) / 1000);
				}
				int32_t lmax = PLJ110_FB_MAX_NITS << 16;
				bl->setProperty("backlight-marketing-table", table, (unsigned)sizeof(table));
				bl->setProperty("LmaxProduct", &lmax, (unsigned)sizeof(lmax));
				bl->setProperty("LmidProduct", (unsigned long long)140, 32);
				bl->setProperty("LminProduct", (unsigned long long)5, 32);
			}
#endif
			if (bl->attach(this)) {
				bl->registerService();
				IOLog("PLJ110 FB: AppleARMBacklight published\n");
			}
		}
		OSSafeReleaseNULL(bl);
	}
	uint32_t accelOn = 1;
	(void)PE_parse_boot_argn("plj110accel", &accelOn, sizeof(accelOn));
	/* hackios: a passive accelerator class ends CoreAnimation's wait; PLJ110
	 * gets no driver properties or MT6789 power/MMIO initialization. */
	IOAcceleratorES *accel = accelOn ? OSTypeAlloc(IOAcceleratorES) : NULL;
	if (accel != NULL && accel->init()) {
		accel->setName("sgx");
		if (accel->attach(this)) {
			if (plj110_board_qcom() || plj110_board()) {
				accel->registerService();
				IOLog("PLJ110 FB: empty IOAcceleratorES published (no 30 s wait in CAMetalContextCreate)\n");
			}
#if defined(ARM64_BOARD_CONFIG_PLJ110)
			if (plj110_board_x676c()) {
				IOLog("PLJ110 GPU: powering on MT6789 Mali-G57 subsystem...\n");

				/* 0. Power on Mali GPU PMIC rails (VGPU + VSRAM_GPU) via MT6789 PWRAP at 0x10026000 */
				volatile uint32_t *pwrap = (volatile uint32_t *)ml_io_map(0x10026000, 0x1000);
				if (pwrap != NULL) {
					auto pwrap_wait_idle = [](volatile uint32_t *p) -> bool {
						for (int retry = 0; retry < 10000; retry++) {
							uint32_t rdata = p[0x0ca8 / 4];
							uint32_t fsm = (rdata >> 16) & 0x7;
							if (fsm == 0) {
								return true;
							}
							if (fsm == 6) {
								p[0x0ca4 / 4] = 1;
							}
							IODelay(1);
						}
						return false;
					};
					auto pwrap_write = [pwrap_wait_idle](volatile uint32_t *p, uint32_t reg, uint32_t val) -> bool {
						if (!pwrap_wait_idle(p)) return false;
						p[0x0c80 / 4] = (1u << 31) | (((reg >> 1) & 0x7fff) << 16) | (val & 0xffff);
						return pwrap_wait_idle(p);
					};
					auto pwrap_read = [pwrap_wait_idle](volatile uint32_t *p, uint32_t reg) -> uint32_t {
						if (!pwrap_wait_idle(p)) return ~0u;
						p[0x0c80 / 4] = (((reg >> 1) & 0x7fff) << 16);
						for (int retry = 0; retry < 10000; retry++) {
							uint32_t rdata = p[0x0ca8 / 4];
							if (((rdata >> 16) & 0x7) == 6) {
								uint32_t val = rdata & 0xffff;
								p[0x0ca4 / 4] = 1;
								return val;
							}
							IODelay(1);
						}
						return ~0u;
					};

					uint32_t vgpu_init = pwrap_read(pwrap, 0x1508);
					uint32_t vsram_init = pwrap_read(pwrap, 0x1bc8);
					IOLog("PLJ110 GPU: PWRAP initial PMIC rails: VGPU_CON0=0x%04x VSRAM_CON0=0x%04x\n",
					    vgpu_init, vsram_init);

					/* Set VGPU target voltage to 0.800V (ELR0 = 0x30) */
					pwrap_write(pwrap, 0x1514, 0x0030);
					/* Enable VGPU Buck regulator (bit 0 = 1) */
					pwrap_write(pwrap, 0x1508, 0x0001);
					/* Enable VSRAM_GPU LDO regulator (bit 0 = 1) */
					pwrap_write(pwrap, 0x1bc8, 0x0001);
					IODelay(500); /* 500us rail ramp-up time */

					uint32_t vgpu_post = pwrap_read(pwrap, 0x1508);
					uint32_t vsram_post = pwrap_read(pwrap, 0x1bc8);
					IOLog("PLJ110 GPU: PWRAP post-enable PMIC rails: VGPU_CON0=0x%04x VSRAM_CON0=0x%04x\n",
					    vgpu_post, vsram_post);
				}

				/*
				 * MT6789 Mali-G57 power-on, reverse-engineered from the stock
				 * mtk_gpufreq_mt6789.ko (GPUEB off => AP-direct MTCMOS path):
				 * __gpufreq_power_control + __gpufreq_mfg[0-3]_control +
				 * __gpufreq_external_cg_control. Bases: SPM 0x10006000,
				 * infracfg_ao 0x10001000, MFG_TOP 0x13fbf000, topckgen 0x10000000.
				 * The power-domain PWR_CON registers live in the SPM bank (NOT in
				 * MFG_TOP as the earlier bring-up wrongly assumed); status is read
				 * from SPM PWR_STATUS (0x16c) and PWR_STATUS_2ND (0x170).
				 */
				volatile uint32_t *infra_ao = (volatile uint32_t *)ml_io_map(0x10001000, 0x1000);
				volatile uint32_t *topck = (volatile uint32_t *)ml_io_map(0x10000000, 0x1000);
				volatile uint32_t *spm = (volatile uint32_t *)ml_io_map(0x10006000, 0x1000);
				volatile uint32_t *mfg_top = (volatile uint32_t *)ml_io_map(0x13fbf000, 0x1000);

				/* 1. Enable the MFG reference-clock mux in topckgen (CLK_CFG_3). */
				if (topck != NULL) {
					topck[0x0058 / 4] = (1u << 18) | (1u << 7); /* CLK_CFG_3_CLR: ungate mfg mux */
					topck[0x0004 / 4] = (1u << 3);              /* CLK_CFG_UPDATE: mfg */
					IODelay(20);
				}

				/*
				 * 2. MTCMOS power-domain bring-up in the SPM bank. PWR_CON bits:
				 *    0=RST_B 1=ISO 2=PWR_ON 3=PWR_ON_2ND 4=CLK_DIS
				 *    8=SRAM_PDN 12=SRAM_PDN_ACK. Per-domain status bit in
				 *    PWR_STATUS(0x16c)+PWR_STATUS_2ND(0x170): MFG0=0x4 MFG1=0x8
				 *    MFG2=0x10 MFG3=0x20. CON offsets 0x308/0x30c/0x310/0x314.
				 */
				if (spm != NULL) {
					volatile uint32_t *sta  = &spm[0x016c / 4];
					volatile uint32_t *sta2 = &spm[0x0170 / 4];
					auto mfg_power_on = [&](uint32_t con_off, uint32_t sta_bit) {
						volatile uint32_t *con = &spm[con_off / 4];
						*con |= (1u << 2);                  /* PWR_ON */
						*con |= (1u << 3);                  /* PWR_ON_2ND */
						for (int i = 0; i < 2000; i++) {
							if ((*sta & sta_bit) && (*sta2 & sta_bit)) break;
							IODelay(10);
						}
						IODelay(100);                       /* power settle */
						*con &= ~(1u << 4);                 /* clear CLK_DIS */
						*con &= ~(1u << 1);                 /* clear ISO */
						*con |= (1u << 0);                  /* RST_B */
						*con &= ~(1u << 8);                 /* clear SRAM_PDN */
						for (int i = 0; i < 2000; i++) {
							if ((*con & (1u << 12)) == 0) break; /* SRAM_PDN_ACK clear */
							IODelay(10);
						}
					};

					IOLog("PLJ110 GPU: SPM PWR_STATUS pre=0x%08x/0x%08x MFG0_CON=0x%08x\n",
					    *sta, *sta2, spm[0x0308 / 4]);

					mfg_power_on(0x0308, 0x4);   /* MFG0 (async/bus) */
					mfg_power_on(0x030c, 0x8);   /* MFG1 (core) */

					/* MFG1 up -> release MFG bus protection in infracfg_ao. */
					if (infra_ao != NULL) {
						infra_ao[0x0718 / 4] = 0x80;
						infra_ao[0x02a4 / 4] = 0x600000;
						infra_ao[0x0718 / 4] = 0x60;
						infra_ao[0x02ac / 4] = 0x200000;
						IODelay(20);
					}

					mfg_power_on(0x0310, 0x10);  /* MFG2 (shader stack 0) */
					mfg_power_on(0x0314, 0x20);  /* MFG3 (shader stack 1) */

					IOLog("PLJ110 GPU: SPM PWR_STATUS post=0x%08x/0x%08x MFG_CON[0..3]=0x%08x 0x%08x 0x%08x 0x%08x\n",
					    *sta, *sta2, spm[0x0308 / 4], spm[0x030c / 4], spm[0x0310 / 4], spm[0x0314 / 4]);
				}

				/*
				 * 3. MFG_TOP external clock-gate control (__gpufreq_external_cg_control).
				 * Runs only after the MFG domains are powered (it writes the MFG_TOP
				 * bank which is itself inside the MFG power domain).
				 */
				if (mfg_top != NULL) {
					/*
					 * bg3d subsys clock gate (mfgcfg lives in syscon@0x13fbf000,
					 * confirmed from device-tree). mtk SETCLR gate reversed from
					 * clk-mt6789-mfgcfg.ko: {sta 0x0, clr 0x8, set 0x4}, shift 0.
					 * Enable = write bit0 to CLR; gated when sta bit0 == 1.
					 */
					mfg_top[0x0008 / 4] = (1u << 0);
					for (int i = 0; i < 1000; i++) {
						if ((mfg_top[0x0000 / 4] & (1u << 0)) == 0) break;
						IODelay(10);
					}

					mfg_top[0x0020 / 4] |= 0x03c00000;
					mfg_top[0x00b0 / 4] &= ~0x0600;
					mfg_top[0x00b4 / 4] |= 0x0010;
					mfg_top[0x00b0 / 4] = (mfg_top[0x00b0 / 4] & ~0x00080100u) | 0x80000;
					mfg_top[0x0024 / 4] |= 1;
					mfg_top[0x0f60 / 4] |= 1;
					IODelay(20);

					/* topckgen MFG clock-stable poll (bit 0x40000 @ CLK_CFG_3 0x50). */
					if (topck != NULL) {
						uint32_t ck = 0;
						for (int i = 0; i < 1000; i++) {
							ck = topck[0x0050 / 4];
							if (ck & 0x40000) break;
							IODelay(10);
						}
						IOLog("PLJ110 GPU: topckgen CLK_CFG_3=0x%08x (mfg stable=%d)\n",
						    ck, (ck & 0x40000) ? 1 : 0);
					}
				}

				/* 4. Read Mali hardware registers */
				volatile uint32_t *mali = (volatile uint32_t *)ml_io_map(0x13000000, 0x4000);
				if (mali != NULL) {
					uint32_t gpu_id = mali[0x0000 / 4];
					uint32_t l2_feat = mali[0x0004 / 4];
					uint32_t tiler_feat = mali[0x000c / 4];
					uint32_t mem_feat = mali[0x0010 / 4];
					uint32_t mmu_feat = mali[0x0014 / 4];
					uint32_t as_present = mali[0x0018 / 4];  /* kbase AS_PRESENT = 0x18 */
					uint32_t js_present = mali[0x001c / 4];  /* kbase JS_PRESENT = 0x1c */
					IOLog("PLJ110 GPU: Mali-G57 ID=0x%08x (Arch %u Rev %u) L2=0x%08x Tiler=0x%08x Mem=0x%08x MMU=0x%08x AS=0x%x JS=0x%x\n",
					    gpu_id, (gpu_id >> 16) & 0xff, (gpu_id >> 12) & 0xf,
					    l2_feat, tiler_feat, mem_feat, mmu_feat, as_present, js_present);

					bool hw_ok = (gpu_id != 0 && gpu_id != ~0u);
					if (hw_ok) {
						accel->setProperty("MetalPluginName", "MaliMetal");
						accel->setProperty("MetalPluginClassName", "MaliMetalDevice");
						accel->setProperty("IOGPUResourcePolicy", 1ULL, 32);
						accel->setProperty("vendor-id", 0x13b5ULL, 32);
						accel->setProperty("device-id", (unsigned long long)gpu_id, 32);
						accel->setProperty("gpu-core-count", 2ULL, 32);
						accel->setProperty(kIOUserClientClassKey, "PLJ110MaliUserClient");
						accel->registerService();
						IOLog("PLJ110 GPU: Mali-G57 registered as MaliMetal / MaliMetalDevice (vendor 0x13b5, device 0x%04x)\n",
						    gpu_id >> 16);
					} else {
						/* RADICAL HONESTY: never spoof device-id 0x9093 when hardware bus returns 0 */
						accel->setProperty("MetalPluginName", "MaliMetal");
						accel->setProperty("MetalPluginClassName", "MaliMetalDevice");
						accel->setProperty("IOGPUResourcePolicy", 1ULL, 32);
						accel->setProperty("vendor-id", 0x13b5ULL, 32);
						accel->setProperty("device-id", 0ULL, 32);
						accel->setProperty("gpu-hardware-status", "offline-stub");
						accel->setProperty(kIOUserClientClassKey, "PLJ110MaliUserClient");
						accel->registerService();
						IOLog("PLJ110 GPU: Mali hardware did not respond (ID=0x%08x). Registered software-stub MaliMetal (device-id 0, offline-stub)\n",
						    gpu_id);
					}
				}
			}
#endif
		}
	}
	OSSafeReleaseNULL(accel);
	/* dpu sm6115 catalog: intf_1 at mdp+0x6a800, mdp at 0x5e01000 */
	fIntf1 = plj110_board_qcom() ? (volatile uint32_t *)ml_io_map(0x05e6b000, 0x1000) : NULL;
	if (fIntf1 != NULL) {
		volatile uint32_t *r = fIntf1 + 0x800 / 4;
		r[0x0a8 / 4] = 0x3;     /* FRAME_LINE_COUNT_EN */
		IOLog("PLJ110 INTF1: te_en %#x config %#x hsync %#x vsync_period %#x hctl %#x active_hctl %#x vstart %#x vend %#x fmt %#x cmd_trig %#x\n",
		    r[0x000 / 4], r[0x004 / 4], r[0x008 / 4], r[0x00c / 4], r[0x03c / 4], r[0x040 / 4],
		    r[0x01c / 4], r[0x024 / 4], r[0x090 / 4], r[0x084 / 4]);
	}
	if (fVig0 != NULL && fCtl0 != NULL) {
		fBootSrc = fVig0[0x14 / 4];
		fBootStride = fVig0[0x24 / 4];
		fScanPhys = fBootSrc;
		fScanStride = fBootStride;
		IOLog("PLJ110 FB: MDP VIG0 src %#x stride %u (boot), direct scanout ready\n",
		    fBootSrc, fBootStride);
		plj110_scanout_set_geometry(fWidth, fHeight, fLogicalW, fLogicalH);
		vm_size_t fsz = (vm_size_t)fRowBytes * fHeight;
		for (int i = 0; i < 2; i++) {
			fFlip[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
			    kIODirectionInOut | kIOMemoryPhysicallyContiguous, fsz, 0x00000000fffff000ull);
			fFlipPhys[i] = fFlip[i] ? fFlip[i]->getPhysicalSegment(0, NULL, kIOMemoryMapperNone) : 0;
		}
		fFadeOrig = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, fsz, page_size);
		fCons = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, fsz, 0x00000000fffff000ull);
		if (fFlip[0] == NULL || fFlip[1] == NULL || fFadeOrig == NULL) {
			OSSafeReleaseNULL(fFlip[0]);
			OSSafeReleaseNULL(fFlip[1]);
			OSSafeReleaseNULL(fFadeOrig);
			OSSafeReleaseNULL(fCons);
		}
		if (fCons != NULL) {
			uint8_t *c = (uint8_t *)fCons->getBytesNoCopy();
			memcpy(c, (const void *)fPixels, fsz);  /* keep what the console drew */
			plj110_dcache_clean((vm_offset_t)(uintptr_t)c, (unsigned)fsz);   /* for panics */
			fConsPhys = fCons->getPhysicalSegment(0, NULL, kIOMemoryMapperNone);
			plj110_cons_fb = this;
			plj110_console_show_hook = plj110_cons_show;
			plj110_console_retarget((vm_offset_t)c);
			fConsShown = true;
			flipFrom(c, fRowBytes);
			IOLog("PLJ110 FB: console double buffered (shadow %#llx)\n", fConsPhys);
		} else {
			OSSafeReleaseNULL(fCons);
		}
	}
	uint32_t hz = plj110_board() ? 60 : 10;
	bool hz_explicit = PE_parse_boot_argn("plj110fb_hz", &hz, sizeof(hz));
	if (plj110_board()) {
		/*
		 * 2026-11-05: measure what LK actually left (never measured before) and,
		 * with plj110_panel_hz=120|60, switch the panel with the stock oplus
		 * timing-switch DCS. Without plj110fb_hz the vsync/LK-submit cadence then
		 * follows the measured panel rate (120 if the panel measures >= ~110 Hz).
		 * If one frame push no longer fits the new refresh period, the panel is
		 * switched back to the rate nearest the original measurement.
		 */
		unsigned xfer0 = 0, xfer1 = 0, before = plj110_panel_probe_log("as LK left it", &xfer0), after = before;
		int want = plj110_arg("plj110_panel_hz", 0);
		if (want != 0 && !plj110_display_cadence_supported((uint32_t)want)) {
			IOLog("PLJ110 PANEL: unsupported plj110_panel_hz=%d; no DCS mode change\n", want);
			want = 0;
		}
		if (want == 120 || want == 60) {
			int r = 0;
			for (unsigned tries = 0; tries < 200 && (r = plj110_lk_panel_set_rate((unsigned)want)) == 0; tries++) IOSleep(1);
			IOLog("PLJ110 PANEL: switch to %d Hz via oplus timing-switch DCS (FF 5A A5 00; 60/7D) r=%d\n", want, r);
			IOSleep(50);
			if (r == 1) after = plj110_panel_probe_log("after switch", &xfer1);
			if (r == 1 && after && xfer1 >= after && before) {
				unsigned back = before < 9100 ? 120 : 60;
				int rb = plj110_lk_panel_set_rate(back);
				IOLog("PLJ110 PANEL: frame push %u us >= refresh %u us; reverted to %u Hz r=%d\n", xfer1, after, back, rb);
				IOSleep(50);
				after = plj110_panel_probe_log("after revert", NULL);
			}
		}
		if (!hz_explicit && after && after < 9100) hz = 120;
		// This paces notifications and LK submissions, not panel PHY timings.
		fTickHz = plj110_display_cadence_select(hz, hz_explicit, after);
		if (fTickHz == 0) {
			IOLog("PLJ110 DISPLAY: unsupported plj110fb_hz=%u; using 60 Hz software cadence\n", hz);
			fTickHz = 60;
		}
		fFlushTicks = 1;
		fCadenceTicks=fCadenceCopies=fCadenceSubmits=fCadenceMissed=0;
		fCadenceGpuBusy=fCadenceDisplayBusy=fCadenceCopyNs=fCadenceMaxCopyNs=fCadenceMaxLateNs=0;
		fCadenceDroppedFence=fCadenceFenceLayers=fCadenceFenceTagged=fCadenceFenceGlobal=0;
		fCadenceCenterFused=0;
		fCadenceSwapArm=0;
		fCadenceTEFrames=fCadenceTETimeouts=fCadenceTEWaitNs=fCadenceTEGapNs=0;
		fPendT = fReadyT = fReadySeq = 0;
		fMetSwaps = fMetDropped = fMetPresents = fMetLatSum = fMetLatMax = fMetLastShownSeq = 0;
		for (unsigned i = 0; i < 6; i++) fMetLatHist[i] = 0;
		nanoseconds_to_absolutetime(plj110_display_cadence_period_ns(fTickHz), &fTickPeriod);
		fCadenceStart = mach_absolute_time();
		fTickDeadline = fCadenceStart + fTickPeriod;
		fVsync->wakeAtTime(fTickDeadline);
		IOLog("PLJ110 DISPLAY cadence: target=%u Hz absolute deadlines;panel mode inherited from LK,not reprogrammed\n", fTickHz);
		/* Register scanout geometry on MTK too: this call only existed in
		 * the Qualcomm VIG0 branch, so CA primary surfaces never got
		 * contiguous scanoutPhys memory and present always copied. */
		plj110_scanout_set_geometry(PLJ110_PANEL_W, PLJ110_PANEL_H, PLJ110_CANVAS_W, PLJ110_CANVAS_H);
		plj110_scanout_init(fTickHz, fRowBytes);
		IOLog("PLJ110 DISPLAY MODE: active=%u supported=0..1 producer_fence=%s debug.plj110_display_mode root-only\n",
		    fPLJ110Mode.active,
		    plj110_render_async_on() ? "available" : "unavailable (async submission off)");
	} else {
		fFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;
		fVsync->setTimeoutUS(PLJ110_FB_VSYNC_US);
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	if (plj110_board()) {
		/* Same identity as the backlight child: CBDisplayModuleHIDiOS
		 * may read the display service instead of the backlight one. */
		setProperty("VendorID", (unsigned long long)PLJ110_DISPLAY_VENDOR_ID, 32);
		setProperty("ProductID", (unsigned long long)PLJ110_DISPLAY_PRODUCT_ID, 32);
		setProperty("kUSBContainerID", PLJ110_DISPLAY_CONTAINER_ID);
	}
	/* VideoToolbox FigGetAlignmentForIOSurfaceOutputToDisplayService and
	 * QuartzCore read this as a dictionary {PlaneBaseAlignmentLinear: n}.
	 * A bare number made mediaserverd throw -[__NSCFNumber objectForKey:]
	 * while building the camera preview sink (diag18, every session). */
	{
		OSDictionary *align = OSDictionary::withCapacity(1);
		OSNumber *linear = OSNumber::withNumber(64ULL, 32);
		if (align && linear && align->setObject("PlaneBaseAlignmentLinear", linear))
			setProperty("DisplayPipePlaneBaseAlignment", align);
		OSSafeReleaseNULL(linear);
		OSSafeReleaseNULL(align);
	}
	/*
	 * Without IOMFBDisplayRefresh, backboardd's QuartzCore keeps a 1/60 s
	 * heartbeat even though vsync notifications already arrive at fTickHz.
	 * Publish the kernel cadence as the CA frame period so the render server
	 * and Apple-bundle display links can run at 120 Hz. plj110_ca_refresh=0 keeps
	 * the old 60 Hz QuartzCore default for comparison.
	 */
	if (plj110_board() && plj110_arg("plj110_ca_refresh", 1) != 0) {
		uint32_t interval = plj110_display_min_refresh_interval(fTickHz);
		OSDictionary *refresh = interval ? OSDictionary::withCapacity(1) : NULL;
		OSNumber *min = interval ? OSNumber::withNumber((unsigned long long)interval, 32) : NULL;
		bool published = refresh && min && refresh->setObject("displayMinRefreshInterval", min) &&
		    setProperty("IOMFBDisplayRefresh", refresh);
		IOLog("PLJ110 DISPLAY CA: IOMFBDisplayRefresh displayMinRefreshInterval=%u (2^32/%u Hz) %s\n",
		    interval, fTickHz, published ? "published" : "not published");
		OSSafeReleaseNULL(min);
		OSSafeReleaseNULL(refresh);
	} else if (plj110_board()) {
		IOLog("PLJ110 DISPLAY CA: IOMFBDisplayRefresh disabled by plj110_ca_refresh=0; QuartzCore 60 Hz default\n");
	}
	registerService();
	IOLog("PLJ110 FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH);
	if (fPLJ110Fill) IOLog("PLJ110 DISPLAY FILL: logical %ux%u -> physical %ux%u;native 1:1 canvas with edge clamp, separate retained canvas;direct/staged bypass disabled\n",
	    PLJ110_CANVAS_W, PLJ110_CANVAS_H, PLJ110_PANEL_W, PLJ110_PANEL_H);
	if (fPLJ110Fill) IOLog("PLJ110 DISPLAY LAYOUT: active=%u (%s) debug.plj110_fill_layout root-only; centre=%u,%u borders=%u/%u/%u/%u\n",
	    plj110_fill_layout_get(), plj110_fill_layout_get() == PLJ110_FILL_LAYOUT_CENTER ? "point-for-point" : "stretch",
	    PLJ110_FILL_CENTER_X, PLJ110_FILL_CENTER_Y, PLJ110_FILL_CENTER_X,
	    PLJ110_PANEL_W - PLJ110_CANVAS_W - PLJ110_FILL_CENTER_X, PLJ110_FILL_CENTER_Y,
	    PLJ110_PANEL_H - PLJ110_CANVAS_H - PLJ110_FILL_CENTER_Y);
	return true;
}

void
AppleCLCD::scheduleVsync(IOTimerEventSource *sender)
{
	if (!plj110_board()) { sender->setTimeoutUS(PLJ110_FB_VSYNC_US); return; }
	IOLockLock(fLock);
	if (fPowerOff) {
		/* Finish/cancel an already armed transfer, then stop software VSync.
		 * RequestPowerChange(on) re-arms under this same lock, so a racing
		 * off callback cannot cancel the new wakeup. */
		if (!fPLJ110SubmitPending && plj110_lk_gui_busy() == 0) sender->cancelTimeout();
		else sender->setTimeoutUS(1000);
		IOLockUnlock(fLock);
		return;
	}
	IOLockUnlock(fLock);
	uint64_t now = mach_absolute_time(), elapsedNs = 0;
	fTickDeadline += fTickPeriod;
	if (now >= fTickDeadline) {
		uint64_t missed = (now - fTickDeadline) / fTickPeriod + 1;
		fCadenceMissed += missed;
		fTickDeadline += missed * fTickPeriod;
	}
	absolutetime_to_nanoseconds(now - fCadenceStart, &elapsedNs);
	if (elapsedNs >= 2000000000ULL) {
		IOLog("PLJ110 DISPLAY cadence: target=%u elapsed_ms=%llu ticks=%llu copies=%llu submits=%llu missed=%llu gpu_defer=%llu lk_defer=%llu ready_shown=%llu copy_avg_us=%llu copy_max_us=%llu late_max_us=%llu fence_down=%llu fence_layers=%llu tagged=%llu global_fallback=%llu center_fused=%llu zero_copy=%llu zero_fallback=%llu zero_clean_avg_us=%llu hwcompose=%llu hwcompose_fallback=%llu;software counters,not panel fps\n",
		 fTickHz,elapsedNs/1000000,fCadenceTicks,fCadenceCopies,fCadenceSubmits,fCadenceMissed,
		 fCadenceGpuBusy,fCadenceDisplayBusy,fCadenceReady,fCadenceCopies?fCadenceCopyNs/fCadenceCopies/1000:0,
		 fCadenceMaxCopyNs/1000,fCadenceMaxLateNs/1000,fCadenceDroppedFence,
		 fCadenceFenceLayers,fCadenceFenceTagged,fCadenceFenceGlobal,fCadenceCenterFused,
		 fCadenceZeroCopy,fCadenceZeroFallback,fCadenceZeroCopy?fCadenceZeroNs/fCadenceZeroCopy/1000:0,fCadenceHwCompose,fCadenceHwFallback);
		fCadenceReady=fCadenceDroppedFence=0;
		fCadenceFenceLayers=fCadenceFenceTagged=fCadenceFenceGlobal=0;
		fCadenceCenterFused=0;
		fCadenceZeroCopy=fCadenceZeroFallback=fCadenceZeroNs=0; fCadenceHwCompose=fCadenceHwFallback=0;
		{
			/* rev252bo metrics: logging only, counted per 2 s window. */
			uint64_t wms = elapsedNs/1000000ULL ? elapsedNs/1000000ULL : 1;
			uint64_t fps10 = fMetPresents*10000ULL/wms;
			uint64_t avg10 = fMetPresents ? fMetLatSum/fMetPresents/100000ULL : 0;
			uint64_t max10 = fMetLatMax/100000ULL;
			IOLog("PLJ110 METRICS frames: window_ms=%llu swaps=%llu presents=%llu dropped=%llu presented_fps=%llu.%llu;counts per window, idle windows have 0 presents\n",
			 wms,fMetSwaps,fMetPresents,fMetDropped,fps10/10,fps10%10);
			IOLog("PLJ110 METRICS latency: avg_ms=%llu.%llu max_ms=%llu.%llu lt8=%llu lt17=%llu lt34=%llu lt50=%llu lt100=%llu ge100=%llu stutter_ge50=%llu;swap arrival to present done\n",
			 avg10/10,avg10%10,max10/10,max10%10,fMetLatHist[0],fMetLatHist[1],fMetLatHist[2],fMetLatHist[3],fMetLatHist[4],fMetLatHist[5],
			 fMetLatHist[4]+fMetLatHist[5]);
			IOLog("PLJ110 METRICS join: shown_gpu_seq=%llu gpu_enqueued=%llu gpu_completed=%llu;shown seq is the global enqueue watermark sampled at swap, not a per-frame fence; FIFO state at window end\n",
			 fMetLastShownSeq,
			 plj110_render_async_on()?plj110_render_async_enqueued():0,
			 plj110_render_async_on()?plj110_render_async_completed():0);
			fMetSwaps=fMetDropped=fMetPresents=fMetLatSum=fMetLatMax=0;
			for (unsigned i = 0; i < 6; i++) fMetLatHist[i] = 0;
		}
		IOLog("PLJ110 DISPLAY TE: frames=%llu timeouts=%llu wait_avg_us=%llu poll_gap_max_us=%llu;fresh TE observed,not scanout completion\n",
		 fCadenceTEFrames,fCadenceTETimeouts,fCadenceTEFrames?fCadenceTEWaitNs/fCadenceTEFrames/1000:0,fCadenceTEGapNs/1000);
		fCadenceTEFrames=fCadenceTETimeouts=fCadenceTEWaitNs=fCadenceTEGapNs=0;
		IOLog("PLJ110 DISPLAY DIAG: te_start_gap_gt480us=%llu copy_gpu_inflight=%llu surf_gpu_after_swap=%llu surf_gpu_after_swap_busy=%llu;per window,read-only\n",
		 fDiagTELate,fDiagCopyInflight,fDiagSurfAfterSwap,fDiagSurfAfterSwapBusy);
		fDiagTELate=fDiagCopyInflight=fDiagSurfAfterSwap=fDiagSurfAfterSwapBusy=0;
		if (fPLJ110GpuTimer != NULL || fPLJ110Double || fCadenceDouble)
			IOLog("PLJ110 DISPLAY gpu-wait: gpu_done_presents=%llu gpu_done_stale=%llu swap_armed=%llu double_frames=%llu canonical_refresh=%llu double=%u shown_slot=%u;plj110g\n",
			 fCadenceGpuDone,fCadenceGpuDoneLate,fCadenceSwapArm,fCadenceDouble,fCadenceDoubleRefresh,fPLJ110Double?1:0,plj110_lk_gui_shown());
		fCadenceGpuDone=fCadenceGpuDoneLate=fCadenceSwapArm=fCadenceDouble=fCadenceDoubleRefresh=0;
		if (plj110_copy_frames != 0 || plj110_copy_fallbacks != 0)
			IOLog("PLJ110 DISPLAY copy-par: frames=%llu fallbacks=%llu helper_wait_avg_us=%llu helper_wait_max_us=%llu;barrier wait after workloop band\n",
			 plj110_copy_frames,plj110_copy_fallbacks,
			 plj110_copy_frames?plj110_copy_wait_ns/plj110_copy_frames/1000:0,
			 plj110_copy_wait_max_ns/1000);
		plj110_copy_frames=plj110_copy_fallbacks=plj110_copy_wait_ns=plj110_copy_wait_max_ns=0;
		fCadenceStart=now; fCadenceTicks=fCadenceCopies=fCadenceSubmits=fCadenceMissed=0;
		fCadenceGpuBusy=fCadenceDisplayBusy=fCadenceCopyNs=fCadenceMaxCopyNs=fCadenceMaxLateNs=0;
	}
	// Skip missed periods rather than burst; processing time does not accumulate
	// into every next period as with setTimeoutUS at the end of a frame.
	sender->wakeAtTime(fTickDeadline);
}

// Same serialized workloop as vsync, but not quantized to the16.7ms
// notification tick. No GPU owner is held while waiting for panel TE.
void AppleCLCD::plj110CommitScanoutHold(unsigned slot) {
	PLJ110Surface *next[] = {
		slot == 3 ? fPLJ110ZeroSurf : nullptr,
		slot == 3 ? fPLJ110ZeroSurf1 : nullptr,
	};
	/* LK waits for the preceding transfer to go idle before programming
	 * this START. An armed or canceled frame cannot retire the old backing. */
	for (unsigned i = 0; i < 2; i++) {
		if (next[i]) next[i]->retain();
		if (fPLJ110ScanoutHold[i]) fPLJ110ScanoutHold[i]->release();
		fPLJ110ScanoutHold[i] = next[i];
	}
}

void AppleCLCD::plj110QueuePresent(unsigned slot, bool force) {
	if (!force && !plj110_display_switch_accepting(&fPLJ110Mode)) return;
	if(fPLJ110SubmitPending)return;   /* a queued, unstarted submit shows the newest pixels of its slot */
	fPLJ110PresentBegan=fPLJ110LastPoll=mach_absolute_time();
	if(!plj110_lk_gui_target(slot==2&&fPLJ110Double?2:0))(void)plj110_lk_gui_target(0);
	fPLJ110PendSlot=slot==2&&fPLJ110Double?2:0;
	int result=plj110_lk_gui_present();
	fPLJ110SubmitPending=result==0;
	if(result==0)fPLJ110PresentTimer->setTimeoutUS(100);
	else if(result==1){plj110CommitScanoutHold(fPLJ110PendSlot);fCadenceSubmits++;fPLJ110ObservePending=true;fPLJ110BusyTicks=0;}
	else IOLog("PLJ110 DISPLAY TE: submit unavailable=%d;no blind START\n",result);
}
/* Zero-copy present queue: same TE gating as plj110QueuePresent, but the
 * next GUI start fetches the validated client surface at pa. False when a
 * submit is already queued or the LK target refuses; caller copies. */
/* Why the last zero-copy queue attempt failed (refused-log d field):
 * 1 display switch not accepting, 2 submit pending, 3 LK target refused
 * (EXDMA range / double-buffer rule), 0x100|n lk_gui_present returned n. */
static int plj110_queue_why;
bool AppleCLCD::plj110QueuePresentSurface(uint64_t pa) {
	if (!plj110_display_switch_accepting(&fPLJ110Mode)) { plj110_queue_why = 1; return false; }
	if (fPLJ110SubmitPending) { plj110_queue_why = 2; return false; }
	if (!plj110_lk_gui_target_surface(pa)) { plj110_queue_why = 3; return false; }
	fPLJ110PresentBegan=fPLJ110LastPoll=mach_absolute_time();
	fPLJ110PendSlot=3;
	int result=plj110_lk_gui_present();
	fPLJ110SubmitPending=result==0;
	if (result==0) fPLJ110PresentTimer->setTimeoutUS(100);
	else if (result==1) { fCadenceSubmits++; fPLJ110ObservePending=true; fPLJ110BusyTicks=0; }
	else { plj110_queue_why = 0x100 | (result & 0xff); (void)plj110_lk_gui_target(0); return false; }
	return true;
}
bool AppleCLCD::plj110QueuePresentSurfaces(uint64_t pa0, uint64_t pa1) {
	if (!plj110_display_switch_accepting(&fPLJ110Mode)) { plj110_queue_why = 1; return false; }
	if (fPLJ110SubmitPending) { plj110_queue_why = 2; return false; }
	if (!plj110_lk_gui_target_surfaces(pa0, pa1)) { plj110_queue_why = 3; return false; }
	fPLJ110PresentBegan=fPLJ110LastPoll=mach_absolute_time();
	fPLJ110PendSlot=3;
	int result=plj110_lk_gui_present();
	fPLJ110SubmitPending=result==0;
	if (result==0) fPLJ110PresentTimer->setTimeoutUS(100);
	else if (result==1) { fCadenceSubmits++; fPLJ110ObservePending=true; fPLJ110BusyTicks=0; }
	else { plj110_queue_why = 0x100 | (result & 0xff); (void)plj110_lk_gui_target(0); return false; }
	return true;
}
void AppleCLCD::plj110PresentFired(OSObject *owner,IOTimerEventSource *sender) {
	auto *fb=(AppleCLCD *)owner;
	if(!fb->fPLJ110SubmitPending)return;
	uint64_t now=mach_absolute_time(),elapsed=0,gap=0;
	absolutetime_to_nanoseconds(now-fb->fPLJ110PresentBegan,&elapsed);
	absolutetime_to_nanoseconds(now-fb->fPLJ110LastPoll,&gap);fb->fPLJ110LastPoll=now;
	if(gap>fb->fCadenceTEGapNs)fb->fCadenceTEGapNs=gap;
	IOLockLock(fb->fLock);bool off=fb->fPowerOff;IOLockUnlock(fb->fLock);
	if(off || elapsed>=50000000ULL) {
		if(!plj110_lk_gui_cancel()){sender->setTimeoutUS(100);return;}
		fb->fPLJ110SubmitPending=false;
		if(!off){fb->fCadenceTETimeouts++;IOLog("PLJ110 DISPLAY TE: no fresh TE within50ms;frame not started,no unsynchronized fallback\n");plj110_lk_gui_probe();}
		return;
	}
	int result=plj110_lk_gui_present();
	if(result==0){sender->setTimeoutUS(100);return;}
	fb->fPLJ110SubmitPending=false;
	if(result==1) {
		fb->plj110CommitScanoutHold(fb->fPLJ110PendSlot);
		fb->fCadenceTEFrames++;fb->fCadenceTEWaitNs+=elapsed;fb->fCadenceSubmits++;
		if(gap>480000ULL)fb->fDiagTELate++;   /* TE may have been seen up to `gap` late */
		fb->fPLJ110ObservePending=true;fb->fPLJ110BusyTicks=0;
	} else {plj110_lk_gui_cancel();IOLog("PLJ110 DISPLAY TE: unavailable=%d;frame not started\n",result);}
}

static int
plj110_frame_fence_state(const uint8_t *rec, const uint64_t seqs[4], uint64_t fallback,
    uint64_t *wait)
{
	int result = PLJ110_DISPLAY_FENCE_DONE;
	if (wait != NULL) *wait = 0;
	if (rec == NULL) return result;
	for (unsigned i = 0; i < 4; i++) {
		uint32_t id = get32(rec, 0x54 + 4 * i);
		uint64_t seq = seqs[i];
		if (id == 0) continue;
		int state;
		if (seq != 0) {
			/* Decoupled producer fence: wait only for the writer sampled
			 * at SwapEnd. The render worker completes jobs in FIFO order,
			 * so the global completed watermark reaching seq proves that
			 * producer finished. Comparing against the per-surface
			 * completed seq instead re-couples the fence to the NEXT
			 * writer: surface completion is suppressed while a newer job
			 * has retagged the surface (plj110_display_job_completes_surface),
			 * so during scrolling the fence chases the newest queued
			 * writer and never passes. A newer writer still in flight is
			 * handled separately by plj110_frame_surface_busy() at copy time,
			 * which shows the ready frame instead of deferring. */
			state = plj110_display_fence_state(seq,
			    plj110_render_async_completed(),
			    plj110_surface_gpu_failed_seq(id));
		} else {
			/* An untagged surface can be the CPU-only canonical surface or a
			 * shadow whose producer was not linked yet. Fall back to the global
			 * FIFO snapshot for this layer instead of treating untagged as
			 * already complete. */
			uint64_t completed = plj110_render_async_completed();
			state = fallback > completed ?
			    PLJ110_DISPLAY_FENCE_PENDING : PLJ110_DISPLAY_FENCE_DONE;
			if (state == PLJ110_DISPLAY_FENCE_PENDING)
				seq = fallback;
		}
		if (state == PLJ110_DISPLAY_FENCE_FAILED) return state;
		if (state == PLJ110_DISPLAY_FENCE_PENDING) {
			result = state;
			if (wait != NULL && seq > *wait) *wait = seq;
		}
	}
	return result;
}

/* True when a writer queued after the sampled producer is still in
 * flight on one of the frame's surfaces: copying now would read the
 * surface mid-clear/draw (black flash). Callers show the ready frame
 * or defer only in this narrow case (surf_gpu_after_swap_busy was
 * 1-9 per 2s window in the 2026-12-17 scroll log, vs gpu_defer
 * 120-183). *wait receives the newest such writer sequence. */
static bool
plj110_frame_surface_busy(const uint8_t *rec, const uint64_t seqs[4],
    uint64_t *wait)
{
	bool busy = false;
	if (wait != NULL) *wait = 0;
	if (rec == NULL) return false;
	uint64_t completed = plj110_render_async_completed();
	for (unsigned i = 0; i < 4; i++) {
		uint32_t id = get32(rec, 0x54 + 4 * i);
		if (id == 0) continue;
		uint64_t queued_now = plj110_surface_gpu_queued_seq(id);
		if (queued_now > seqs[i] && queued_now > completed &&
		    plj110_surface_gpu_failed_seq(id) < queued_now) {
			busy = true;
			if (wait != NULL && queued_now > *wait) *wait = queued_now;
		}
	}
	return busy;
}

bool
AppleCLCD::plj110FrameFencePendingLocked(void)
{
	if (!plj110_render_async_on()) return false;
	uint64_t wait = 0;
	if (fPLJ110Mode.active != PLJ110_DISPLAY_MODE_PRODUCER_CPU &&
	    fPendSeq > plj110_render_async_completed()) return true;
	if (plj110_frame_fence_state(fPending, fPendProducerSeq, fPendSeq, &wait) ==
	    PLJ110_DISPLAY_FENCE_PENDING) return true;
	/* Producer done but a newer writer owns the surface: not copyable
	 * yet unless a clean ready frame can be shown instead. */
	return plj110_frame_surface_busy(fPending, fPendProducerSeq, &wait) &&
	    !(fReadyValid &&
	      !plj110_frame_surface_busy(fReady, fReadyProducerSeq, NULL));
}

/* The request is published by the sysctl handler and consumed here, on the
 * display workloop. No BSD thread ever takes fLock or touches LK/DSI state. */
void
AppleCLCD::plj110ModeTick(void)
{
	uint32_t request = __atomic_exchange_n(&sPLJ110DisplayModeRequest, UINT32_MAX,
	    __ATOMIC_ACQ_REL);
	uint32_t layout = __atomic_exchange_n(&sPLJ110FillLayoutRequest, UINT32_MAX,
	    __ATOMIC_ACQ_REL);
	bool changed = false;
	IOLockLock(fLock);
	if (layout != UINT32_MAX) {
		if (layout >= PLJ110_FILL_LAYOUT_COUNT) {
			IOLog("PLJ110 DISPLAY LAYOUT: request=%u rejected\n", layout);
		} else if (layout != plj110_fill_layout_get()) {
			__atomic_store_n(&sPLJ110FillLayoutActive, layout, __ATOMIC_RELEASE);
			IOLog("PLJ110 DISPLAY LAYOUT: active=%u (%s)\n", layout,
			    layout == PLJ110_FILL_LAYOUT_CENTER ? "point-for-point" : "stretch");
		}
	}
	if (request != UINT32_MAX) {
		if (!plj110_display_switch_request(&fPLJ110Mode, request)) {
			IOLog("PLJ110 DISPLAY MODE: request=%u rejected\n", request);
		} else {
			changed = true;
			IOLog("PLJ110 DISPLAY MODE: request=%u active=%u phase=%u\n",
			    request, fPLJ110Mode.active, fPLJ110Mode.phase);
		}
	}
	if (changed && fPLJ110Mode.phase == PLJ110_DISPLAY_SWITCH_STABLE)
		goto out;
	if (fPLJ110Mode.phase != PLJ110_DISPLAY_SWITCH_STABLE) {
		int armed = plj110_lk_gui_armed_state();
		int busy = plj110_lk_gui_dsi_busy();
		struct plj110_display_switch_observation o = {};
		/* A START can finish before the first 1 ms switch tick. Keep the
		 * already-issued transfer visible until vsync observes BUSY clear, or
		 * RESTORE_WAIT would mistake a fast transfer for no progress. */
		o.pending_or_armed = fPLJ110SubmitPending || armed > 0 || fPLJ110ObservePending;
		o.dsi_busy = busy > 0;
		if (fPLJ110Mode.phase == PLJ110_DISPLAY_SWITCH_SETTLE_TE)
			o.fresh_te = plj110_lk_gui_te_consume() > 0;
		struct plj110_display_switch_action a = plj110_display_switch_step(&fPLJ110Mode, &o);
		if (a.start_canonical) {
			plj110QueuePresent(0, true);
			bool started = fPLJ110SubmitPending || fPLJ110ObservePending;
			plj110_display_switch_started(&fPLJ110Mode, started);
			if (!started)
				IOLog("PLJ110 DISPLAY MODE: canonical restore unavailable; falling back\n");
		}
		if (a.activated) {
			__atomic_store_n(&sPLJ110DisplayModeActive, fPLJ110Mode.active,
			    __ATOMIC_RELEASE);
			IOLog("PLJ110 DISPLAY MODE: active=%u transitions=%llu\n",
			    fPLJ110Mode.active, fPLJ110Mode.transitions);
		}
		if (a.fell_back) {
			__atomic_store_n(&sPLJ110DisplayModeActive, PLJ110_DISPLAY_MODE_GLOBAL_CPU,
			    __ATOMIC_RELEASE);
			IOLog("PLJ110 DISPLAY MODE: fallback=0 count=%llu\n",
			    fPLJ110Mode.fallbacks);
		}
	}
out:
	if (fPLJ110Mode.phase != PLJ110_DISPLAY_SWITCH_STABLE && fPLJ110ModeTimer != NULL)
		fPLJ110ModeTimer->setTimeoutUS(1000);
	IOLockUnlock(fLock);
}

void
AppleCLCD::plj110ModeFired(OSObject *owner, IOTimerEventSource *sender)
{
	(void)sender;
	((AppleCLCD *)owner)->plj110ModeTick();
}

/* Boot token plj110lo (see plj110_lk_scan_overlays in pe_serial.c): LK leaves its
 * orange-state layer enabled, a 1256x2760 buffer at a 5024-byte pitch that
 * plj110_lk_layer() rejects because it demands the 5120 boot stride. Nothing ever
 * refreshes that layer, so LK's banner keeps blending over every frame we
 * push. Zeroing its memory makes it contribute transparent black; no display
 * register is touched. IOMemoryDescriptor::withPhysicalAddress is the route
 * the boot scanout already uses; a frame-sized ml_io_map_wcomb() from pexpert
 * would take io_map()'s permanent 8 MiB io_submap and panic (rev247 lo:
 * kmem_alloc(14139392) failed with KERN_NO_SPACE 10 s into boot).
 * rev248 lo proved the target (the banner vanished) but also logged
 * "creating writable mapping from IOMemoryDescriptor(kIODirectionOut)": the
 * direction is kIODirectionInOut now, like plj110_surface_create_physical().
 * plj110lo=2 reads and reports the same statistics without writing, so one binary
 * can answer whether the clear itself is what changes the run. */
static void
plj110_report_lk_overlay(const char *stage, unsigned engine, uint64_t address,
    const volatile uint32_t *pixels, uint32_t pitch, uint32_t height)
{
	const uint32_t row_words = pitch / 4;
	uint32_t hash = 0;
	unsigned sampled = 0, ink = 0, opaque_black = 0, transparent = 0, other_alpha = 0;
	unsigned min_x = 0xffffffffu, max_x = 0, min_y = 0xffffffffu, max_y = 0;
	const uint64_t started = mach_absolute_time();
	for (unsigned y = 0; y < 256; y++) {
		const uint32_t row = (uint32_t)((uint64_t) y * height / 256);
		for (unsigned x = 0; x < 256; x++) {
			const uint32_t col = (uint32_t)((uint64_t) x * row_words / 256);
			const uint32_t word = pixels[(uint64_t) row * row_words + col];
			hash = (hash << 5) | (hash >> 27);
			hash ^= word;
			sampled++;
			const unsigned alpha = word >> 24;
			if (alpha == 0) {
				transparent++;
			} else if (word == 0xff000000u) {
				opaque_black++;
			} else if (word & 0xffffffu) {
				ink++;
				if (col < min_x) min_x = col;
				if (col > max_x) max_x = col;
				if (row < min_y) min_y = row;
				if (row > max_y) max_y = row;
			} else {
				other_alpha++;
			}
		}
	}
	const uint64_t read_us = (mach_absolute_time() - started) / 1000;
	IOLog("PLJ110 LK overlay %s: i=%u pa=%llx %ux%u grid=%u ink=%u opaque_black=%u "
	    "transparent=%u other_alpha=%u bbox=%d..%d,%d..%d checksum=%08x in %llu us\n",
	    stage, engine, address, row_words, height, sampled, ink, opaque_black,
	    transparent, other_alpha, ink ? (int) min_x : -1, ink ? (int) max_x : -1,
	    ink ? (int) min_y : -1, ink ? (int) max_y : -1, hash, read_us);
}

static void
plj110_clear_lk_overlays(void)
{
	static bool done;
	if (done) {
		return;
	}
	done = true;
	const int level = plj110_lk_overlay_level();
	unsigned queued = 0;
	for (unsigned index = 0; ; index++) {
		uint64_t address = 0, bytes = 0;
		unsigned engine = 0;
		uint32_t pitch = 0, height = 0;
		if (!plj110_lk_overlay(index, &address, &bytes, &engine, &pitch, &height)) {
			break;
		}
		queued++;
		IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
		    address, bytes, kIODirectionInOut);
		if (memory == NULL) {
			IOLog("PLJ110 LK overlay: i=%u pa=%llx no descriptor\n", engine, address);
			continue;
		}
		IOMemoryMap *map = NULL;
		volatile uint32_t *pixels = NULL;
		if (memory->prepare(kIODirectionInOut) == kIOReturnSuccess) {
			map = memory->map(kIOMapWriteCombineCache);
			if (map != NULL) {
				pixels = (volatile uint32_t *)(uintptr_t)map->getVirtualAddress();
			}
		}
		if (pixels == NULL) {
			IOLog("PLJ110 LK overlay: i=%u pa=%llx not mapped; banner left alone\n", engine, address);
		} else if (level != 1) {
			plj110_report_lk_overlay("observe", engine, address, pixels, pitch, height);
			IOLog("PLJ110 LK overlay: i=%u pa=%llx nothing written (plj110lo=%d)\n", engine, address, level);
		} else {
			plj110_report_lk_overlay("before", engine, address, pixels, pitch, height);
			const uint64_t words = bytes / 4;
			const uint64_t started = mach_absolute_time();
			for (uint64_t k = 0; k < words; k++) {
				pixels[k] = 0;
				if (!(k & 0x3ffffu)) {
					plj110_watchdog_pet();
				}
			}
			__asm__ volatile("dsb sy" ::: "memory");
			const uint64_t clear_us = (mach_absolute_time() - started) / 1000;
			plj110_report_lk_overlay("after", engine, address, pixels, pitch, height);
			IOLog("PLJ110 LK overlay: i=%u pa=%llx %llu B zeroed in %llu us\n",
			    engine, address, (unsigned long long) bytes, (unsigned long long) clear_us);
		}
		if (map != NULL) {
			map->release();
		}
		memory->complete(kIODirectionInOut);
		memory->release();
	}
	IOLog("PLJ110 LK overlay: %u rejected layer buffer(s) queued (plj110lo=%d)\n", queued, level);
}

/* Present part of the vsync tick, also run by the GPU-completion timer
 * (gpu-wait). Entered with fLock held; returns with it released. Both callers
 * run on fWorkLoop, so they never interleave with each other or with
 * plj110PresentFired (the only place a queued GUI submit starts). */
void
AppleCLCD::plj110TryPresentLocked(bool tick, uint64_t count)
{
	AppleCLCD *fb = this;
	fb->fPLJ110DoubleFrame = false;
	bool flush = fb->fDirty && (!tick || (count % fb->fFlushTicks) == 0);
	if (!plj110_display_switch_accepting(&fb->fPLJ110Mode)) flush = false;
	int displayOwner=0;
	bool fenced=false,useReady=false;
	uint64_t waitSeq = fb->fPendSeq;
	int fenceState = PLJ110_DISPLAY_FENCE_DONE;
	PLJ110Surface *staleReady[4] = {};
	if(flush && plj110_board()) {
		// fLock -> GPU owner is TRY-only; never wait in the inverse order.
		// Hold native GPU ownership from before taking the pending frame through
		// its CPU copy. Keep dirty+IOSurface holds intact when either engine is busy.
		/* A/B (boot-arg token plj110qd, with the frontend's threaded submit): the
		 * steady-state present is a CPU copy of a held IOSurface (GPU staging
		 * only runs for the first frames), so do not compete with GPU submits
		 * for metal_service_lock. rev245 plj110q1: gpu_defer rose 2.9 -> 10.1/s. */
		static int lockFree=-1;
		if(lockFree<0){int v=0;lockFree=PE_parse_boot_argn("plj110qd",&v,sizeof(v))||plj110_render_async_on()?1:0;
			IOLog("PLJ110 DISPLAY: present %s the GPU owner lock (plj110qd / async submission %s)\n",lockFree?"without":"with",
			 plj110_render_async_on()?"on: present waits on the producer fence sampled at swap":"off");}
		/* Mode 0 keeps the historical global watermark. Mode 1 samples each
		 * layer's producer sequence at SwapEnd and waits for those surfaces to
		 * complete (or fail), independent of unrelated jobs queued later. */
		if (plj110_render_async_on()) {
			/* Ready double buffer: the fallback frame is only shown when
			 * no newer writer is overwriting its surfaces either. */
			bool readyClean = fb->fReadyValid &&
			    !plj110_frame_surface_busy(fb->fReady, fb->fReadyProducerSeq, NULL);
			if (fb->fPLJ110Mode.active == PLJ110_DISPLAY_MODE_PRODUCER_CPU) {
				fenceState = plj110_frame_fence_state(fb->fPending,
				    fb->fPendProducerSeq, fb->fPendSeq, &waitSeq);
				if (fenceState == PLJ110_DISPLAY_FENCE_FAILED) {
					if (tick) fb->fCadenceGpuBusy++;
					memcpy(staleReady, fb->fPendHold, sizeof(staleReady));
					bzero(fb->fPendHold, sizeof(fb->fPendHold));
					bzero(fb->fPendProducerSeq, sizeof(fb->fPendProducerSeq));
					fb->fDirty = false;
					fb->fCadenceDroppedFence++;
					fenced = false;
					useReady = readyClean;
					if (!useReady) flush = false;
					IOLog("PLJ110 DISPLAY FENCE: producer failed;frame dropped,ready=%u\n",
					    useReady ? 1u : 0u);
				} else {
					fenced = fenceState == PLJ110_DISPLAY_FENCE_PENDING;
					if (!fenced) {
						/* Producer done, but the next writer already owns
						 * the surface: show the clean ready frame now
						 * instead of deferring to that writer. Only
						 * when no clean ready exists does the present
						 * wait (gpu-wait arms on the writer seq). */
						uint64_t busy_wait = 0;
						if (plj110_frame_surface_busy(fb->fPending,
							fb->fPendProducerSeq, &busy_wait)) {
							fenced = true;
							waitSeq = busy_wait;
						}
					}
					useReady = fenced && readyClean;
				}
			} else {
				fenced = fb->fPendSeq > plj110_render_async_completed();
				if (!fenced) {
					/* Mode 0's global watermark cannot see a writer queued
					 * into a pending layer surface after SwapEnd. Show the
					 * clean ready frame, or defer until that writer
					 * completes when none exists. */
					uint64_t busy_wait = 0;
					if (plj110_frame_surface_busy(fb->fPending,
						fb->fPendProducerSeq, &busy_wait)) {
						fenced = true;
						waitSeq = busy_wait;
					}
				}
				useReady = fenced && readyClean;
			}
		}
		displayOwner=(lockFree||fenced)?0:plj110_render_display_try_enter();
		if((fenced&&!useReady)||displayOwner<0) {
			if(tick)fb->fCadenceGpuBusy++;
			flush=false;useReady=false;
			/* gpu-wait: present as soon as this frame's fence passes. Re-check
			 * after arming so a completion between the two reads is not lost. */
			if(fenced&&displayOwner>=0&&fb->fPLJ110GpuTimer) {
				fb->fPLJ110WaitSeq=waitSeq?waitSeq:fb->fPendSeq;
				__atomic_store_n(&fb->fPLJ110GpuWait,true,__ATOMIC_RELEASE);
				if(fb->fPLJ110WaitSeq<=plj110_render_async_completed()&&__atomic_exchange_n(&fb->fPLJ110GpuWait,false,__ATOMIC_ACQ_REL))
					fb->fPLJ110GpuTimer->setTimeoutUS(1);
			}
		}else {
			/* gpu-wait double buffer: compose into the slot the panel is not
			 * fetching; DSI busy no longer defers. A queued, not yet started
			 * submit (same workloop, cannot start under us) is overwritten with
			 * the newer pixels, unless it targets the slot being fetched. */
			const uint8_t *cand=useReady?fb->fReady:fb->fPending;
			bool dbl=fb->fPLJ110Double&&!fb->fConsShown&&fb->plj110RecDoubleOK(cand)&&
			 !(fb->fPLJ110SubmitPending&&fb->fPLJ110PendSlot==plj110_lk_gui_shown());
			if(dbl)fb->fPLJ110DoubleFrame=true;
			else if(fb->fPLJ110SubmitPending || plj110_lk_gui_busy()==1) {if(tick)fb->fCadenceDisplayBusy++;flush=false;}
		}
	}
	uint8_t *rec = NULL;
	uint64_t shownT = 0, shownSeq = 0;   /* metrics: arrival time and GPU seq of the shown frame */
	PLJ110Surface *taken[4] = {};
	uint64_t producerAtSwap[4] = {};
	if (flush) {
		rec = (uint8_t *)IOMallocData(PLJ110_FB_SWAP_REC_SIZE);
		if (rec != NULL)
			memcpy(producerAtSwap, useReady ? fb->fReadyProducerSeq : fb->fPendProducerSeq, sizeof(producerAtSwap));
		if (rec != NULL && useReady) {
			/* Newest swap still rendering: show the newest complete one. The
			 * pending frame stays dirty and is shown once its fence passes. */
			memcpy(rec, fb->fReady, PLJ110_FB_SWAP_REC_SIZE);
			shownT = fb->fReadyT; shownSeq = fb->fReadySeq;
			memcpy(taken, fb->fReadyHold, sizeof(taken));
			bzero(fb->fReadyHold, sizeof(fb->fReadyHold));
			fb->fReadyValid = false;fb->fCadenceReady++;
		} else if (rec != NULL) {
			memcpy(rec, fb->fPending, PLJ110_FB_SWAP_REC_SIZE);
			shownT = fb->fPendT; shownSeq = fb->fPendSeq;
			fb->fDirty = false;
			memcpy(taken, fb->fPendHold, sizeof(taken));
			bzero(fb->fPendHold, sizeof(fb->fPendHold));
			if (fb->fReadyValid) {   /* older than what we show now */
				memcpy(staleReady, fb->fReadyHold, sizeof(staleReady));
				bzero(fb->fReadyHold, sizeof(fb->fReadyHold));
				fb->fReadyValid = false;
			}
		}
	}
	if(displayOwner>0 && rec==NULL) {plj110_render_owner_leave();displayOwner=0;}
	/* frames replaced at the previous vsync have been latched by now */
	PLJ110Surface *retire[4];
	memcpy(retire, fb->fRetireHold, sizeof(retire));
	bzero(fb->fRetireHold, sizeof(fb->fRetireHold));
	IOLockUnlock(fb->fLock);
	plj110_hold_set(retire, false);
	plj110_hold_set(staleReady, false);
	if (fb->fConsShown && plj110_console_copy_dirty(fb->backBuffer())) {
		fb->flipBack();
	}
	if (rec != NULL && plj110_board() && plj110_render_async_on()) {
		/* Diagnostic only: sampled just before the CPU copy, no decision changes. */
		const uint64_t enq = plj110_render_async_enqueued(), comp = plj110_render_async_completed();
		if (comp < enq) fb->fDiagCopyInflight++;
		for (unsigned i = 0; i < 4; i++) {
			uint32_t id = get32(rec, 0x54 + 4 * i);
			if (id == 0) continue;
			uint64_t q = plj110_surface_gpu_queued_seq(id);
			if (q > producerAtSwap[i]) {
				fb->fDiagSurfAfterSwap++;
				if (q > comp) fb->fDiagSurfAfterSwapBusy++;
			}
		}
	}
	if (rec != NULL) {
		uint64_t began=mach_absolute_time();
		fb->fPLJ110OwnerHeld=displayOwner>0||!plj110_board();
		if (!plj110_scanout_leased()) fb->present(rec);   /* Phase 5: a native scan-out client holds the panel */
		else plj110_scanout_note_skip();
		if(fb->fPLJ110DoubleFrame)fb->fCadenceDouble++;
		if(!tick)fb->fCadenceGpuDone++;
		if (shownT != 0) {
			/* rev252bo: swap arrival -> present done, per shown frame (includes the GPU
			 * wait and the CPU copy). Idle time without swaps is not counted. */
			uint64_t lat = 0;
			absolutetime_to_nanoseconds(mach_absolute_time() - shownT, &lat);
			uint64_t ms = lat / 1000000ULL;
			unsigned bin = ms < 8 ? 0 : ms < 17 ? 1 : ms < 34 ? 2 : ms < 50 ? 3 : ms < 100 ? 4 : 5;
			fb->fMetPresents++;
			fb->fMetLatSum += lat;
			if (lat > fb->fMetLatMax) fb->fMetLatMax = lat;
			fb->fMetLatHist[bin]++;
			fb->fMetLastShownSeq = shownSeq;
		}
		fb->fPLJ110OwnerHeld=false;
		if(displayOwner>0) {plj110_render_owner_leave();displayOwner=0;}
		if(plj110_board() && !fb->fPLJ110ZeroFrame) {
			uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-began,&ns);
			fb->fCadenceCopies++;fb->fCadenceCopyNs+=ns;
			if(ns>fb->fCadenceMaxCopyNs)fb->fCadenceMaxCopyNs=ns;
		}
		fb->fPLJ110ZeroFrame=false;
		IOFreeData(rec, PLJ110_FB_SWAP_REC_SIZE);
		IOLockLock(fb->fLock);
		memcpy(fb->fRetireHold, fb->fShowHold, sizeof(taken));
		memcpy(fb->fShowHold, taken, sizeof(taken));
		IOLockUnlock(fb->fLock);
	} else {
		IOLockLock(fb->fLock);
		memcpy(fb->fRetireHold, fb->fShowHold, sizeof(fb->fRetireHold));
		bzero(fb->fShowHold, sizeof(fb->fShowHold));
		IOLockUnlock(fb->fLock);
	}
	fb->fPLJ110DoubleFrame = false;
}

/* The completion hook only arms this timer; the present runs here, on the
 * workloop, exactly as a tick would run it. */
void
AppleCLCD::plj110GpuDoneFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	(void)sender;
	IOLockLock(fb->fLock);
	if (fb->fPowerOff || fb->fConsShown || !fb->fDirty ||
	    fb->plj110FrameFencePendingLocked()) {
		if (fb->fDirty && !fb->fPowerOff) fb->fCadenceGpuDoneLate++;
		IOLockUnlock(fb->fLock);
		return;
	}
	fb->plj110TryPresentLocked(false, 0);
}

static AppleCLCD *sPLJ110GpuWaitFb;
/* Render worker context, render_async_lock already dropped. Arm once per
 * deferred frame; never touches fLock. */
static void
plj110_fb_render_done(uint64_t completed)
{
	AppleCLCD *fb = sPLJ110GpuWaitFb;
	if (fb == NULL || !__atomic_load_n(&fb->fPLJ110GpuWait, __ATOMIC_ACQUIRE) || completed < fb->fPLJ110WaitSeq) return;
	if (__atomic_exchange_n(&fb->fPLJ110GpuWait, false, __ATOMIC_ACQ_REL)) fb->plj110GpuTimerArm();
}

bool
AppleCLCD::plj110RecDoubleOK(const uint8_t *rec)
{
	/* Fill always composes to a separate cached canvas, even for the default
	 * RAM surface or blend=0. Keep the existing pending/shown-slot exclusion. */
	if (fPLJ110Fill) return fPLJ110FillCanvas != NULL && fPLJ110Slot2 != NULL && !fPowerOff && fConsolePaused;
	/* Only frames present() composes entirely in the cached shadow: at least
	 * one layer, none of them the panel's own default surface (userspace
	 * drawing in place), blending on (the shadow path exists only then). */
	if (!plj110_blend_enabled() || fPLJ110Slot2 == NULL || fPowerOff || !fConsolePaused) return false;
	unsigned layers = 0;
	for (uint32_t layer = 0; layer < PLJ110_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		if (id == 0) continue;
		if (fSurface != NULL && id == fSurface->id) return false;
		layers++;
	}
	return layers != 0;
}

void
AppleCLCD::plj110GpuWaitSetup(void)
{
	if (plj110_perf(4)) {
		fPLJ110GpuTimer = IOTimerEventSource::timerEventSource(this, &AppleCLCD::plj110GpuDoneFired);
		if (fPLJ110GpuTimer != NULL && fWorkLoop->addEventSource(fPLJ110GpuTimer) == kIOReturnSuccess) {
			sPLJ110GpuWaitFb = this;
			plj110_render_done_hook = plj110_fb_render_done;
		} else {
			OSSafeReleaseNULL(fPLJ110GpuTimer);
		}
	}
	IOLog("PLJ110 DISPLAY gpu-wait: present on GPU completion %s (plj110g bit 4)\n", fPLJ110GpuTimer ? "ON" : "off");
	/* Second GUI buffer: LK slot 2 of the reserved framebuffer block (whole
	 * 0x3660000 block is outside XNU RAM, plj110/tools/mkadt.py FB_SIZE). Mapped
	 * like the LK overlay (IOMemoryDescriptor, not ml_io_map: io_submap). */
	if (plj110_perf(16) && plj110_lk_gui_target(2) != 0) {
		const uint64_t pa = plj110_lk_gui_target(2);
		(void)plj110_lk_gui_target(0);
		fPLJ110Slot2Mem = IOMemoryDescriptor::withPhysicalAddress(pa, (IOByteCount)fRowBytes * fHeight, kIODirectionInOut);
		if (fPLJ110Slot2Mem != NULL && fPLJ110Slot2Mem->prepare(kIODirectionInOut) == kIOReturnSuccess) {
			fPLJ110Slot2Map = fPLJ110Slot2Mem->map(kIOMapWriteCombineCache);
			if (fPLJ110Slot2Map != NULL) fPLJ110Slot2 = (uint8_t *)(uintptr_t)fPLJ110Slot2Map->getVirtualAddress();
		}
		if (fPLJ110Slot2 != NULL && fRowBytes == 5120 && fWidth == 1256 && fHeight == 2760) {
			/* Start identical to the canonical slot so a stray fetch shows the boot picture. */
			memcpy(fPLJ110Slot2, (const void *)fPixels, (size_t)fRowBytes * fHeight);
			__asm__ volatile("dsb sy" ::: "memory");
			fPLJ110Double = true;
		} else {
			OSSafeReleaseNULL(fPLJ110Slot2Map);
			fPLJ110Slot2 = NULL;
		}
		IOLog("PLJ110 DISPLAY gpu-wait: double buffer slot2 pa=%llx %s\n", pa, fPLJ110Double ? "ON" : "mapping failed;single buffer");
	} else {
		IOLog("PLJ110 DISPLAY gpu-wait: double buffer off (plj110g bit 16 or LK layout)\n");
	}
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	if (plj110_board()) {
		IOLockLock(fb->fLock);
		bool off = fb->fPowerOff;
		if (off) {
			fb->fPLJ110ComposeValid = false;
			if (fb->fPLJ110SubmitPending && plj110_lk_gui_cancel()) {
				fb->fPLJ110SubmitPending = false;
				fb->fPLJ110PresentTimer->cancelTimeout();
			}
		}
		IOLockUnlock(fb->fLock);
		if (off) { fb->scheduleVsync(sender); return; }
	}
	uint64_t now = mach_absolute_time();
	if (plj110_board()) {
		(void)plj110_scanout_tick(fb);   /* Phase 5 native scan-out flips */
		fb->fCadenceTicks++;
		uint64_t late=0;
		if(now>fb->fTickDeadline)absolutetime_to_nanoseconds(now-fb->fTickDeadline,&late);
		if(late>fb->fCadenceMaxLateNs)fb->fCadenceMaxLateNs=late;
	}
	uint64_t count = ++fb->fVsyncCount;
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		0, 0,
	};

	IOLockLock(fb->fLock);
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(PLJ110_FB_NOTIFY_VSYNC, values, 6);
	}
	if (fb->fIntf1 != NULL && (count % 300) == 0) {
		uint32_t frames = fb->fIntf1[(0x800 + 0x0ac) / 4];
		IOLog("PLJ110 INTF1: %u frames in 5 s (line %u, te_en %#x)\n",
		    frames - fb->fIntfFrames, fb->fIntf1[(0x800 + 0x0b0) / 4], fb->fIntf1[0x800 / 4]);
		fb->fIntfFrames = frames;
	}
	if (fb->fPowerOff) {
		fb->fPLJ110ComposeValid = false;  /* the fade below writes the panel directly */
		if(plj110_board()) {
			// Do not let an armed GUI transfer start after a power-off request,
			// or fade memory while DSI is still reading the previous picture.
			if(fb->fPLJ110SubmitPending && plj110_lk_gui_cancel()) {
				fb->fPLJ110SubmitPending=false;fb->fPLJ110PresentTimer->cancelTimeout();
			}
			if(fb->fPLJ110SubmitPending || plj110_lk_gui_busy()!=0) {
				IOLockUnlock(fb->fLock);fb->scheduleVsync(sender);return;
			}
		}
		/*
		 * topaz: fade in cached memory and flip whole frames to the MDP.
		 * Fading the uncached boot framebuffer in place crawled down the panel.
		 */
		if (fb->fDsi != NULL) {
			/* the panel is dark (DCS 0x51 0); keep the last frame */
			IOLockUnlock(fb->fLock);
			fb->scheduleVsync(sender);
			return;
		}
		if (fb->fFadeOrig != NULL) {
			uint32_t step = fb->fFadeStep;
			if (step <= PLJ110_FB_FADE_STEPS) {
				fb->fFadeStep = step + 1;
			}
			bool front = fb->fFlip[0] != NULL && fb->fScanPhys == fb->fFlipPhys[fb->fFlipIdx];
			const uint8_t *src = front ? (const uint8_t *)fb->fFlip[fb->fFlipIdx]->getBytesNoCopy() :
			    fb->fLastVA ? fb->fLastVA :
			    fb->fConsShown ?
			    (const uint8_t *)fb->fCons->getBytesNoCopy() : (const uint8_t *)fb->fPixels;
			uint32_t srcStride = (!front && fb->fLastVA) ? fb->fLastStride : fb->fRowBytes;
			IOLockUnlock(fb->fLock);
			if (step <= PLJ110_FB_FADE_STEPS) {
				fb->fadeStep(src, srcStride, step);
			}
			fb->scheduleVsync(sender);
			return;
		}
		if (fb->fVig0 != NULL && fb->fScanPhys != fb->fBootSrc) {
			fb->scanFrom(fb->fBootSrc, fb->fBootStride);
		}
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		fb->scheduleVsync(sender);
		return;
	}
	fb->plj110TryPresentLocked(true, count);   /* releases fLock */
	/* Retry a busy GUI submission on the same serialized timer workloop.
	 * No timeout/reset or clock/PHY changes. Latest composed pixels win. */
	if (plj110_board()) {
		IOLockLock(fb->fLock);
		bool publish_allowed=!fb->fPowerOff&&!fb->fConsShown&&!fb->fDirty&&!fb->fPLJ110SubmitPending;
		IOLockUnlock(fb->fLock);
		if(plj110_desktop_frame_poll((uint8_t *)fb->fPixels,fb->fRowBytes,fb->fWidth,fb->fHeight,plj110_fb_present_seq,
		    publish_allowed&&plj110_lk_gui_busy()==0)) {
			fb->fPLJ110ComposeValid=false;  // GPU result was copied into the panel
			fb->plj110QueuePresent();
			IOLog("PLJ110 DESKTOP FRAME: generation=%llu LK asynchronous fresh-TE submit\n",plj110_fb_present_seq);
		}
		static unsigned heartbeat;
		if (++heartbeat % 600 == 0) {
			IOLog("PLJ110 GUI heartbeat: swap_id=%u dirty=%u retry=%u power_off=%u busy=%d\n",
			 fb->fSwapID,fb->fDirty,fb->fPLJ110SubmitPending,fb->fPowerOff,plj110_lk_gui_busy());
			plj110_lk_gui_probe();
			plj110_clear_lk_overlays();
			/* Transport check without CoreBrightness: once the desktop is
			 * composing, send the default DBV once (with 0x52/0x0A readback). */
			static bool blProbe;
			if (fb->fPLJ110Bl && !blProbe && fb->fSwapID >= 60 && fb->fBlCall != NULL) {
				blProbe = true;
				thread_call_enter(fb->fBlCall);
			}
		}
		if (fb->fPLJ110ObservePending) {
			int busy=plj110_lk_gui_busy();
			if (busy!=1 || ++fb->fPLJ110BusyTicks==120) {
				fb->fPLJ110ObservePending=false;
				static unsigned observations;
				if (observations++<12) {
					IOLog("PLJ110 GUI status: ticks=%u busy=%d (idle is not scanout proof)\n",fb->fPLJ110BusyTicks,busy);
					plj110_lk_gui_probe();
					plj110_clear_lk_overlays();
				}
			}
		}
	}
	if (plj110_board_x676c()) {
		fb->mtkDsiPush();
	}
	fb->scheduleVsync(sender);
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

static uint32_t plj110_fb_swaps_logged;
struct plj110_fb_sample { uint32_t samples,nonblack,opaque,checksum; };
static struct plj110_fb_sample
plj110_fb_sample_grid(const uint8_t *pixels,uint32_t width,uint32_t height,uint32_t stride,uint32_t grid)
{
 struct plj110_fb_sample sample={};
 if(!pixels||!width||!height||stride<(uint64_t)width*4)return sample;
 if(grid<2||grid>128)grid=32;
 for(uint32_t y=0;y<grid;y++)for(uint32_t x=0;x<grid;x++){
  uint32_t v;uint64_t off=(uint64_t)((uint64_t)y*(height-1)/(grid-1))*stride+(uint64_t)((uint64_t)x*(width-1)/(grid-1))*4;
  memcpy(&v,pixels+off,sizeof(v));sample.samples++;
  if(v&0x00ffffffU)sample.nonblack++;
  if(v>>24)sample.opaque++;
  sample.checksum=(sample.checksum*16777619U)^v;
 }
 return sample;
}

static unsigned plj110_fb_probe_count;
static uint64_t plj110_fb_swap_count;

/* Copy each enabled layer's surface into the panel memory (no scaling). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg plj110fb_hz,
 * default 60 Hz on PLJ110, with explicit 120 Hz pacing; 10 Hz elsewhere).
 */
void
AppleCLCD::swap(const uint8_t *rec)
{
	PLJ110Surface *held[4] = {};
	uint64_t producer[4] = {};
	uint32_t mask = get32(rec, 0x104);
	for (uint32_t i = 0; i < 4 && i < PLJ110_FB_LAYERS; i++) {
		uint32_t sid = get32(rec, 0x54 + 4 * i);
		if ((plj110_board() || (mask & (1u << i))) && sid != 0 && (held[i] = plj110_surface_copy(sid)) != NULL) {
			plj110_hold(held[i], true);
		}
		if (sid != 0) producer[i] = plj110_surface_gpu_queued_seq(sid);
	}
	IOLockLock(fLock);
	PLJ110Surface *dropped[4];
	/* Ready promotion uses the decoupled producer fence in both modes:
	 * the replaced frame becomes the ready fallback as soon as its own
	 * producer finished, not when the global FIFO drains to the swap
	 * watermark. A frame a newer writer is already overwriting is not
	 * promoted; its contents are no longer the swapped frame. */
	bool pendingComplete = false;
	if (fDirty && plj110_render_async_on()) {
		uint64_t wait = 0;
		pendingComplete = plj110_frame_fence_state(fPending, fPendProducerSeq,
		    fPendSeq, &wait) == PLJ110_DISPLAY_FENCE_DONE &&
		    !plj110_frame_surface_busy(fPending, fPendProducerSeq, NULL);
	}
	if (pendingComplete) {
		/* The frame being replaced already finished rendering but was never
		 * shown: keep it as the ready fallback instead of dropping it. */
		if (fReadyValid) fMetDropped++;   /* previous ready fallback is superseded */
		memcpy(dropped, fReadyHold, sizeof(dropped));
		memcpy(fReady, fPending, PLJ110_FB_SWAP_REC_SIZE);
		memcpy(fReadyHold, fPendHold, sizeof(fReadyHold));
		memcpy(fReadyProducerSeq, fPendProducerSeq, sizeof(fReadyProducerSeq));
		fReadyValid = true;
		fReadyT = fPendT;
		fReadySeq = fPendSeq;
	} else {
		if (fDirty) fMetDropped++;        /* replaced before shown */
		memcpy(dropped, fPendHold, sizeof(dropped));      /* replaced before shown */
	}
	memcpy(fPending, rec, PLJ110_FB_SWAP_REC_SIZE);
	fDirty = true;
	fPendT = mach_absolute_time();
	fMetSwaps++;
	if (plj110_board()) plj110_ui_swap();
	/* Sample the global FIFO watermark at swap. It is not a per-frame fence:
	 * this snapshot alone cannot prove which jobs belong to this frame. */
	fPendSeq = plj110_render_async_on() ? plj110_render_async_enqueued() : 0;
	memcpy(fPendProducerSeq, producer, sizeof(fPendProducerSeq));
	for (unsigned i = 0; i < 4; i++) {
		if (get32(rec, 0x54 + 4 * i) == 0) continue;
		fCadenceFenceLayers++;
		if (producer[i] != 0) fCadenceFenceTagged++;
		else fCadenceFenceGlobal++;
	}
	memcpy(fPendHold, held, sizeof(held));
	/* Arm gpu-wait now, not at the next tick: the completion hook presents
	 * as soon as this frame's producer fence (or a newer writer into its
	 * surfaces) completes; if it already has, the timer presents at once.
	 * plj110GpuDoneFired re-checks power/console/fence on the workloop, and
	 * TryPresentLocked still defers on DSI busy, so this only removes the
	 * tick-quantized discovery delay. Mode 0 keeps its global watermark. */
	bool swapArm = false;
	uint64_t swapWait = 0;
	if (plj110_board() && fPLJ110GpuTimer != NULL && !fPowerOff && !fConsShown &&
	    plj110_render_async_on()) {
		if (fPLJ110Mode.active == PLJ110_DISPLAY_MODE_PRODUCER_CPU) {
			uint64_t wait = 0;
			int state = plj110_frame_fence_state(fPending, fPendProducerSeq,
			    fPendSeq, &wait);
			uint64_t busyWait = 0;
			bool busy = state == PLJ110_DISPLAY_FENCE_DONE &&
			    plj110_frame_surface_busy(fPending, fPendProducerSeq, &busyWait);
			swapWait = busy ? busyWait : wait;
			swapArm = state != PLJ110_DISPLAY_FENCE_FAILED;
		} else {
			swapWait = fPendSeq;
			swapArm = true;
		}
		if (swapArm) {
			/* 0 = producer already complete: present at once, do not wait
			 * for the global watermark (unrelated jobs queued later). */
			fPLJ110WaitSeq = swapWait;
			__atomic_store_n(&fPLJ110GpuWait, true, __ATOMIC_RELEASE);
			fCadenceSwapArm++;
		}
	}
	IOLockUnlock(fLock);
	if (swapArm && fPLJ110WaitSeq <= plj110_render_async_completed() &&
	    __atomic_exchange_n(&fPLJ110GpuWait, false, __ATOMIC_ACQ_REL))
		plj110GpuTimerArm();
	plj110_hold_set(dropped, false);
	if ((++plj110_fb_swap_count % 1000) == 0) {
		IOLog("PLJ110 FB: %llu swaps\n", plj110_fb_swap_count);
	}
}

void
AppleCLCD::scanFrom(uint64_t pa, uint32_t stride)
{
	fVig0[0x14 / 4] = (uint32_t)pa;
	fVig0[0x24 / 4] = stride;
	__asm__ volatile("dsb sy" ::: "memory");
	fCtl0[0x18 / 4] = 0x20001;      /* flush VIG0 + CTL: latched at the next vsync */
	__asm__ volatile("dsb sy" ::: "memory");
	fScanPhys = pa;
	fScanStride = stride;
}

/*
 * DCS long write through the DSI command DMA path (topaz-woa: the TPG FIFO
 * path is a no-op on this DSI 2.4.1). The packet lives in a contiguous
 * buffer below 4 GiB; header = word count, data type 0x39, flags last|long.
 */
static inline uint32_t dsi_rd(volatile uint8_t *b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void dsi_wr(volatile uint8_t *b, uint32_t o, uint32_t v)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

bool
AppleCLCD::dsiDcsLong(const uint8_t *payload, uint32_t len)
{
	if (fDsi == NULL || fDsiBuf == NULL || len > 60) {
		return false;
	}
	uint8_t hdr[4] = { (uint8_t)len, (uint8_t)(len >> 8), 0x39, 0xc0 };   /* long write, last|long */
	return dsiSend(hdr, payload, len);
}

bool
AppleCLCD::dsiSend(const uint8_t hdr[4], const uint8_t *payload, uint32_t len)
{
	if (fDsi == NULL || fDsiBuf == NULL || len > 60) {
		return false;
	}
	uint8_t *p = (uint8_t *)fDsiBuf->getBytesNoCopy();
	uint32_t size = (4 + len + 3) & ~3u;
	memset(p, 0xff, 64);
	memcpy(p, hdr, 4);
	if (len) {
		memcpy(p + 4, payload, len);
	}
	plj110_dcache_clean((vm_offset_t)(uintptr_t)p, 64);
	uint32_t ctrl = dsi_rd(fDsi, 0x004), trig = dsi_rd(fDsi, 0x084);
	if ((trig & 7) != 4) {
		dsi_wr(fDsi, 0x084, (trig & ~7u) | 4);  /* DMA trigger: software */
	}
	dsi_wr(fDsi, 0x004, ctrl | 4 | 1);              /* CMD_MODE_EN | DSI_EN */
	dsi_wr(fDsi, 0x110, dsi_rd(fDsi, 0x110) | 1);   /* clear CMD_DMA_DONE */
	dsi_wr(fDsi, 0x15c, 0);                          /* no test pattern */
	dsi_wr(fDsi, 0x048, (uint32_t)fDsiBufPhys);
	dsi_wr(fDsi, 0x04c, size);
	uint32_t dma = dsi_rd(fDsi, 0x03c);
	dsi_wr(fDsi, 0x03c, dma & ~(1u << 26));          /* high speed */
	dsi_wr(fDsi, 0x090, 1);                          /* SW trigger */
	bool done = false;
	for (int i = 0; i < 100 && !done; i++) {
		done = (dsi_rd(fDsi, 0x110) & 1) != 0;
		if (!done) {
			IODelay(200);
		}
	}
	dsi_wr(fDsi, 0x110, dsi_rd(fDsi, 0x110) | 1);
	dsi_wr(fDsi, 0x03c, dma);
	dsi_wr(fDsi, 0x004, ctrl);
	if (trig != dsi_rd(fDsi, 0x084)) {
		dsi_wr(fDsi, 0x084, trig);
	}
	return done;
}

/* DCS 0x28 display off / 0x29 display on (short write, no parameter) */
void
AppleCLCD::setPanelOn(bool on)
{
	uint8_t hdr[4] = { (uint8_t)(on ? 0x29 : 0x28), 0, 0x05, 0x80 };
	IOLockLock(fBlLock);
	bool done = dsiSend(hdr, NULL, 0);
	IOLockUnlock(fBlLock);
	IOLog("PLJ110 FB: panel display %s: %s\n", on ? "on" : "off", done ? "done" : "NO DONE");
}

void
AppleCLCD::setPanelLevel(uint32_t level)
{
	uint8_t cmd[3] = { 0x51, (uint8_t)(level >> 8), (uint8_t)level };   /* MSB first */
	if (fPLJ110Bl) {
		/*
		 * Only between frames: plj110_lk_panel_dcs returns 0 while a frame is in
		 * flight or the submit lock is held. Runs on fBlCall, so sleeping is
		 * fine. The first two sends read back 0x52 (DBV) and 0x0A (0x9C =
		 * healthy per the panel's ESD config).
		 */
		uint32_t rd[4] = {};
		int r = 0;
		unsigned tries = 0;
		IOLockLock(fBlLock);
		bool readback = fPLJ110BlSent < 2;
		while (tries < 100 && (r = plj110_lk_panel_dcs(cmd, sizeof(cmd), readback, rd)) == 0) {
			tries++;
			IOSleep(1);
		}
		if (r == 1) {
			fPLJ110BlSent++;
		} else {
			fPLJ110BlFail++;
		}
		fPLJ110BlBusy += tries;
		uint32_t sent = fPLJ110BlSent, fail = fPLJ110BlFail, busy = fPLJ110BlBusy;
		IOLockUnlock(fBlLock);
		if (sent <= 8 || r != 1 || (sent % 32) == 0) {
			IOLog("PLJ110 BL: DBV %u (0x%03x) r=%d retries=%u sent=%u fail=%u busy_total=%u cmdq0=%08x con=%08x\n",
			    level, level, r, tries, sent, fail, busy, rd[2], rd[3]);
		}
		if (readback && r == 1) {
			IOLog("PLJ110 BL: readback 0x52 di=%02x dbv=%02x%02x, 0x0A di=%02x mode=%02x (0x9c healthy)\n",
			    rd[0] & 0xff, (rd[0] >> 8) & 0xff, (rd[0] >> 16) & 0xff, rd[1] & 0xff, (rd[1] >> 8) & 0xff);
		}
		return;
	}
	IOLockLock(fBlLock);
	bool done = dsiDcsLong(cmd, sizeof(cmd));
	IOLockUnlock(fBlLock);
	static uint32_t logs;
	if (logs++ < 8 || !done) {
		IOLog("PLJ110 FB: panel level %#x: %s\n", level, done ? "done" : "NO DONE");
	}
}

/*
 * CoreBrightness (SetIOMFBBrightness) sets IOMFBBrightnessLevel on the
 * framebuffer: nits in 16.16. It also animates the dim before the display
 * turns off, so the panel dims while iOS keeps drawing, as on an iPhone.
 */
IOReturn
AppleCLCD::setProperties(OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	plj110_bl_log("iomfb", d);
	OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject("IOMFBBrightnessLevel")) : NULL;
	if (n == NULL || !blReady()) {
		return kIOReturnUnsupported;
	}
	uint64_t v = n->unsigned64BitValue();
	setProperty("IOMFBBrightnessLevel", v, 32);
	uint64_t level;
	if (fPLJ110Bl) {
		/* 0..PLJ110_FB_MAX_NITS nits -> DBV 2..3515 (linear; no HBM) */
		level = PLJ110_BL_DBV_MIN + (v * (PLJ110_BL_DBV_MAX - PLJ110_BL_DBV_MIN)) / ((uint64_t)PLJ110_FB_MAX_NITS << 16);
		if (level > PLJ110_BL_DBV_MAX) {
			level = PLJ110_BL_DBV_MAX;
		}
	} else {
		/* 0..PLJ110_FB_MAX_NITS nits -> DBV 1..0x7ff */
		level = (v * 0x7ffull) / ((uint64_t)PLJ110_FB_MAX_NITS << 16);
		if (level > 0x7ff) {
			level = 0x7ff;
		}
		if (level < 1) {
			level = 1;
		}
	}
	if (fPLJ110Bl && fPLJ110BlDirect) {
		return kIOReturnSuccess;   /* recorded above; AppleARMBacklight "brightness" owns the level */
	}
	IOLockLock(fLock);
	fBlLevel = (uint32_t)level;
	fPLJ110BlFadeMs = 0;
	fPLJ110BlGen++;
	IOLockUnlock(fLock);
	/*
	 * CoreBrightness runs inside backboardd and ramps the level in many small
	 * synchronous steps; waiting for the DSI here stalled rendering. Only note
	 * the level; a thread call sends the latest one.
	 */
	if (fBlCall != NULL) {
		thread_call_enter(fBlCall);
	}
	return kIOReturnSuccess;
}

void
AppleCLCD::blWork(thread_call_param_t p0, __unused thread_call_param_t p1)
{
	AppleCLCD *fb = (AppleCLCD *)p0;
	/*
	 * Latest wins. A FadePeriod request is stepped every 16 ms from the level
	 * last sent; a newer request (fPLJ110BlGen) restarts from wherever the fade is.
	 */
	for (;;) {
		IOLockLock(fb->fLock);
		uint32_t level = fb->fBlLevel, fadeMs = fb->fPLJ110BlFadeMs, gen = fb->fPLJ110BlGen;
		bool off = fb->fPowerOff;
		IOLockUnlock(fb->fLock);
		if (off) {
			/* PLJ110 has no Qualcomm fDsi. Blank through the already proven
			 * LK DBV path; bypass the lit-screen minimum clamp of 2.
			 * Do not send unqualified panel SLEEP_IN or cut shared rails. */
			if (fb->fPLJ110Bl && fb->fBlSent != 0) {
				fb->setPanelLevel(0);
				fb->fBlSent = 0;
			}
			return;
		}
		if (level == fb->fBlSent) {
			return;
		}
		uint32_t from = fb->fBlSent == ~0u ? level : fb->fBlSent;
		uint32_t steps = fb->fPLJ110Bl && fadeMs >= 32 ? fadeMs / 16 : 1;
		bool restarted = false;
		for (uint32_t i = 1; i <= steps; i++) {
			uint32_t v = (uint32_t)((int64_t)from + ((int64_t)level - (int64_t)from) * (int64_t)i / (int64_t)steps);
			if (v != fb->fBlSent) {
				fb->fBlSent = v;
				fb->setPanelLevel(v);
			}
			if (i < steps) {
				IOSleep(16);
				IOLockLock(fb->fLock);
				restarted = gen != fb->fPLJ110BlGen || fb->fPowerOff;
				IOLockUnlock(fb->fLock);
				if (restarted) {
					break;
				}
			}
		}
		if (!restarted) {
			return;
		}
	}
}

void
AppleCLCD::plj110BacklightRequest(uint32_t level, uint32_t fadeMs)
{
	if (level < PLJ110_BL_DBV_MIN) {
		level = PLJ110_BL_DBV_MIN;          /* oplus drops level 1; 0 would blank the panel */
	}
	if (level > PLJ110_BL_DBV_MAX) {
		level = PLJ110_BL_DBV_MAX;
	}
	IOLockLock(fLock);
	fPLJ110BlDirect = true;
	fBlLevel = level;
	fPLJ110BlFadeMs = fadeMs;
	fPLJ110BlGen++;
	uint32_t n = ++fPLJ110BlRequests;
	IOLockUnlock(fLock);
	if (n <= 8 || (n % 64) == 0) {
		IOLog("PLJ110 BL STATS: requests=%u level=%u fade_ms=%u sent=%u fail=%u busy_total=%u last_written=%u\n",
		    n, level, fadeMs, fPLJ110BlSent, fPLJ110BlFail, fPLJ110BlBusy, fBlSent);
	}
	if (fBlCall != NULL) {
		thread_call_enter(fBlCall);     /* never wait here: backboardd's brightness thread */
	}
}

static void
plj110_bl_log(const char *who, OSDictionary *d)
{
	static uint32_t logs;
	if (d == NULL || logs >= 24) {
		return;
	}
	OSCollectionIterator *it = OSCollectionIterator::withCollection(d);
	OSSymbol *k;
	while (it != NULL && (k = OSDynamicCast(OSSymbol, it->getNextObject())) != NULL) {
		OSObject *v = d->getObject(k);
		OSNumber *n = OSDynamicCast(OSNumber, v);
		if (logs++ < 24) {
			IOLog("PLJ110 BL: %s set %s = %s %llu\n", who, k->getCStringNoCopy(),
			    v ? v->getMetaClass()->getClassName() : "null", n ? n->unsigned64BitValue() : 0);
		}
	}
	OSSafeReleaseNULL(it);
}

IOReturn
AppleARMBacklight::setProperties(OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	plj110_bl_log("backlight", d);
	/* CoreBrightness: {brightness (IODisplayParameters units), FadePeriod (16.16 s)} */
	OSNumber *b = d ? OSDynamicCast(OSNumber, d->getObject("brightness")) : NULL;
	if (b != NULL && fFB != NULL && fFB->fPLJ110Bl) {
		int64_t req = (int32_t)b->unsigned32BitValue();
		uint32_t level = req < 0 ? 0 : req > PLJ110_BL_DBV_MAX ? PLJ110_BL_DBV_MAX : (uint32_t)req;
		OSNumber *f = OSDynamicCast(OSNumber, d->getObject("FadePeriod"));
		uint64_t ms = f ? ((uint64_t)f->unsigned32BitValue() * 1000) >> 16 : 0;
		if (ms > 5000) {
			ms = 5000;
		}
		fFB->plj110BacklightRequest(level, (uint32_t)ms);
		publishLevel(level, 0, PLJ110_BL_DBV_MAX);
		return kIOReturnSuccess;
	}
	OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject("brightness-nits")) : NULL;
#if VERSION_MAJOR >= 24
	if (n != NULL && fFB != NULL && fFB->fPLJ110Bl) {
		/* iOS 27 BrightnessControl/CoreBrightness: signed 16.16 nits, so the
		 * plain-nits guess below would turn 0.5 nits into full brightness. */
		int64_t nits = (int32_t)n->unsigned32BitValue();
		if (nits < 0) {
			nits = 0;
		}
		uint64_t dbv = PLJ110_BL_DBV_MIN + ((uint64_t)nits * (PLJ110_BL_DBV_MAX - PLJ110_BL_DBV_MIN)) /
		    ((uint64_t)PLJ110_FB_MAX_NITS << 16);
		uint32_t level = dbv > PLJ110_BL_DBV_MAX ? PLJ110_BL_DBV_MAX : (uint32_t)dbv;
		fFB->plj110BacklightRequest(level, 0);
		publishLevel(level, 0, PLJ110_BL_DBV_MAX);
		setProperty("brightness-nits", n);
		return kIOReturnSuccess;
	}
#endif
	if (n != NULL && fFB != NULL) {
		OSDictionary *m = OSDictionary::withCapacity(1);
		/* same 16.16 nits scale as IOMFBBrightnessLevel */
		uint64_t v = n->unsigned64BitValue();
		if (v < 0x10000) {
			v <<= 16;               /* plain nits */
		}
		OSNumber *nn = OSNumber::withNumber(v, 64);
		m->setObject("IOMFBBrightnessLevel", nn);
		fFB->setProperties(m);
		nn->release();
		m->release();
		setProperty("brightness-nits", n);
	}
	return kIOReturnSuccess;
}

void
AppleARMBacklight::publishLevel(uint32_t value, uint32_t min, uint32_t max)
{
	OSDictionary *brightness = OSDictionary::withCapacity(3), *parameters = OSDictionary::withCapacity(1);
	OSNumber *nmin = OSNumber::withNumber((unsigned long long)min, 32);
	OSNumber *nmax = OSNumber::withNumber((unsigned long long)max, 32);
	OSNumber *cur = OSNumber::withNumber((unsigned long long)(value > max ? max : value), 32);
	if (brightness && parameters && nmin && nmax && cur) {
		brightness->setObject("min", nmin);
		brightness->setObject("max", nmax);
		brightness->setObject("value", cur);
		parameters->setObject("brightness", brightness);
#if VERSION_MAJOR >= 24
		/* BrightnessControl reads the current level here, in millinits */
		OSDictionary *milli = OSDictionary::withCapacity(3);
		uint64_t span = max > min ? max - min : 1, at = value > max ? max : value < min ? min : value;
		const struct { const char *key; uint64_t v; } mn[] = {
			{ "min", 0 }, { "max", PLJ110_FB_MAX_NITS * 1000ull },
			{ "value", (at - min) * PLJ110_FB_MAX_NITS * 1000ull / span },
		};
		for (unsigned i = 0; milli != NULL && i < 3; i++) {
			OSNumber *v = OSNumber::withNumber((unsigned long long)mn[i].v, 32);
			if (v != NULL) {
				milli->setObject(mn[i].key, v);
				v->release();
			}
		}
		if (milli != NULL) {
			parameters->setObject("BrightnessMilliNits", milli);
			milli->release();
		}
#endif
		setProperty("IODisplayParameters", parameters);
	}
	OSSafeReleaseNULL(nmin); OSSafeReleaseNULL(nmax); OSSafeReleaseNULL(cur);
	OSSafeReleaseNULL(brightness); OSSafeReleaseNULL(parameters);
}

/* panic: show the console frame (MMIO only, no locks) */
static void
plj110_cons_show(void)
{
	AppleCLCD *fb = plj110_cons_fb;
	if (fb != NULL && fb->fVig0 != NULL && fb->fScanPhys != fb->fConsPhys) {
		fb->scanFrom(fb->fConsPhys, fb->fRowBytes);
	}
	mtk_dsi_push_hw();
}

void
AppleCLCD::mtkDsiPush(void)
{
	mtk_dsi_push_hw();
}

void
AppleCLCD::fadeStep(const uint8_t *src, uint32_t srcStride, uint32_t step)
{
	uint8_t *orig = (uint8_t *)fFadeOrig->getBytesNoCopy();
	uint8_t *out = backBuffer();
	if (step == 0) {
		/* snapshot what is on screen (one slow read of the frame) */
		for (uint32_t y = 0; y < fHeight; y++) {
			memcpy(orig + (uint64_t)y * fRowBytes, src + (uint64_t)y * srcStride, (size_t)fWidth * 4);
		}
	}
	/* linear fade: each channel * m / 32, m from 32 down to 0 */
	uint32_t m = 32 - (step * 32 + PLJ110_FB_FADE_STEPS / 2) / PLJ110_FB_FADE_STEPS;
	for (uint32_t y = 0; y < fHeight; y++) {
		const uint32_t *in = (const uint32_t *)(orig + (uint64_t)y * fRowBytes);
		uint32_t *o = (uint32_t *)(out + (uint64_t)y * fRowBytes);
		for (uint32_t x = 0; x < fWidth; x++) {
			uint32_t p = in[x];
			uint32_t lo = (((p & 0x00ff00ffu) * m) >> 5) & 0x00ff00ffu;
			uint32_t hi = ((((p >> 8) & 0x00ff00ffu) * m) >> 5) & 0x00ff00ffu;
			o[x] = lo | (hi << 8);
		}
	}
	flipBack();
}

/* Clean the back buffer and point the MDP at it (latched at its vsync). */
void
AppleCLCD::flipBack(void)
{
	uint32_t idx = fFlipIdx ^ 1;
	plj110_dcache_clean((vm_offset_t)(uintptr_t)fFlip[idx]->getBytesNoCopy(), (unsigned)fFlip[idx]->getLength());
	scanFrom(fFlipPhys[idx], fRowBytes);
	fFlipIdx = idx;
	if (plj110_board_x676c()) {
		if (fPixels != 0 && fFlip[idx] != NULL) {
			memcpy((void *)fPixels, fFlip[idx]->getBytesNoCopy(), (size_t)fRowBytes * fHeight);
			plj110_dcache_clean((vm_offset_t)fPixels, (unsigned)((size_t)fRowBytes * fHeight));
		}
		mtkDsiPush();
	}
}

void
AppleCLCD::flipFrom(const uint8_t *src, uint32_t srcStride)
{
	uint8_t *dst = backBuffer();
	if (srcStride == fRowBytes) {
		memcpy(dst, src, (size_t)fRowBytes * fHeight);
	} else {
		for (uint32_t y = 0; y < fHeight; y++) {
			memcpy(dst + (uint64_t)y * fRowBytes, src + (uint64_t)y * srcStride, (size_t)fWidth * 4);
		}
	}
	flipBack();
}

#include "PLJ110DisplayBackend.inc"

/*
 * NativeMetal V2 Phase 5: native scan-out pool (PLJ110ScanoutPool.h). Off unless plj110_metal_native=1
 * and plj110_present_cpu_copy is not 1 (then ALLOC_SCANOUT answers Unsupported and the frontend keeps
 * the CPU-copy / CoreAnimation path). Backing = LK reservation slots 3 and 2 under the same
 * single-engine rule as the GUI double buffer. While a client holds the lease the swap path
 * keeps retiring CoreAnimation frames but does not draw them (counted); flips run on this
 * workloop from vsyncFired: pick the newest frame whose submission completed, program it as the
 * GUI target and let the TE-gated two-phase LK step start it. Never device-tested.
 */
extern "C" uint64_t plj110_lk_scanout_slot_pa(unsigned slot);
extern "C" uint64_t plj110_lk_gui_target_pa(uint64_t pa);
extern "C" int plj110_lk_gui_present(void);
static const uint64_t kPLJ110ScanoutSlotBytes = 5120ull * 2784ull;   /* PLJ110_LK_SLOT */
static const uint32_t kPLJ110ScanoutStride = 5120;
static_assert((kPLJ110ScanoutSlotBytes & 16383) == 0, "scan-out slot is a 16 KiB multiple");
static plj110_display::ScanoutPool sPLJ110Scanout;
static IOLock *sPLJ110ScanoutLock;
static int sPLJ110ScanoutOn;              /* 1 after plj110_scanout_init accepted the boot */
static uint32_t sPLJ110ScanoutHz;
static uint64_t sPLJ110ScanoutShownAt;    /* mach time of the last native flip start */
static uint64_t sPLJ110ScanoutSkipped;    /* CoreAnimation swaps not drawn while leased */
static bool sPLJ110ScanoutRestore;        /* lease ended: show the framebuffer's canonical slot again */

static void
plj110_scanout_init(uint32_t hz, uint32_t row_bytes)
{
	if (sPLJ110ScanoutLock != NULL || !plj110_board()) {
		return;
	}
	const bool native = plj110_arg("plj110_metal_native", 0) == 1;
	const bool cpu_copy = plj110_arg("plj110_present_cpu_copy", 0) == 1;
	plj110_display::pool_init(&sPLJ110Scanout);
	sPLJ110ScanoutHz = hz;
	if (!native || cpu_copy || row_bytes != kPLJ110ScanoutStride) {
		IOLog("PLJ110 SCANOUT: native scan-out off (plj110_metal_native=%d plj110_present_cpu_copy=%d stride=%u)\n",
		    native ? 1 : 0, cpu_copy ? 1 : 0, row_bytes);
		return;
	}
	sPLJ110ScanoutLock = IOLockAlloc();
	sPLJ110ScanoutOn = sPLJ110ScanoutLock != NULL;
	IOLog("PLJ110 SCANOUT: native scan-out %s slots=%s%s %ux%u stride=%u hz=%u;flip on completed submission\n",
	    sPLJ110ScanoutOn ? "ON" : "off (no lock)", plj110_lk_scanout_slot_pa(3) ? "3" : "-", plj110_lk_scanout_slot_pa(2) ? "2" : "-",
	    PLJ110_PANEL_W, PLJ110_PANEL_H, kPLJ110ScanoutStride, hz);
}

extern "C" bool
plj110_scanout_geometry(PLJ110ScanoutGeometry *out)
{
	if (out == NULL) {
		return false;
	}
	bzero(out, sizeof(*out));
	if (sPLJ110ScanoutOn != 1) {
		return false;
	}
	for (unsigned s = 2; s <= 3; s++) {
		out->count += plj110_lk_scanout_slot_pa(s) != 0;
	}
	out->width = PLJ110_PANEL_W;
	out->height = PLJ110_PANEL_H;
	out->stride = kPLJ110ScanoutStride;
	out->format = 80;              /* MTLPixelFormatBGRA8Unorm = PLJ110_RENDER_SCANOUT_FORMAT_BGRA8 */
	out->hz = sPLJ110ScanoutHz;
	out->bytes = kPLJ110ScanoutSlotBytes;
	return out->count != 0;
}

extern "C" int
plj110_scanout_add(uintptr_t owner, uint32_t handle, PLJ110ScanoutGrant *out)
{
	PLJ110ScanoutGeometry geo;
	if (out == NULL || !owner || !handle || !plj110_scanout_geometry(&geo)) {
		return kIOReturnUnsupported;
	}
	int kr = kIOReturnNoResources;
	IOLockLock(sPLJ110ScanoutLock);
	if (sPLJ110Scanout.lease && sPLJ110Scanout.lease != owner) {
		kr = kIOReturnBusy;
	} else {
		static const unsigned order[2] = {3, 2};   /* slot 2 last: it may still hold the GUI frame */
		for (unsigned k = 0; k < 2; k++) {
			const unsigned s = order[k];
			const uint64_t pa = plj110_lk_scanout_slot_pa(s);
			if (!pa || plj110_display::pool_slot_used(sPLJ110Scanout, s)) {
				continue;
			}
			plj110_display::ScanoutEntry e = {pa, geo.bytes, owner, handle, s, geo.stride, geo.width, geo.height, geo.format};
			plj110_display::Scanout window;
			plj110_display::Reject reject = plj110_display::RejectNone;
			if (!plj110_display::validate_entry(e, true, PLJ110_PANEL_W, PLJ110_PANEL_H, &window, &reject)) {
				IOLog("PLJ110 SCANOUT: slot %u pa=%llx refused by the display backend reject=%d\n", s, pa, (int)reject);
				kr = kIOReturnUnsupported;
				break;
			}
			if (plj110_display::pool_add(&sPLJ110Scanout, e) >= 0) {
				out->phys = pa;
				out->bytes = geo.bytes;
				out->slot = s;
				out->stride = geo.stride;
				out->width = geo.width;
				out->height = geo.height;
				kr = kIOReturnSuccess;
			}
			break;
		}
	}
	IOLockUnlock(sPLJ110ScanoutLock);
	return kr;
}

extern "C" bool
plj110_scanout_remove(uintptr_t owner, uint32_t handle)
{
	if (sPLJ110ScanoutOn != 1) {
		return false;
	}
	IOLockLock(sPLJ110ScanoutLock);
	const bool had = sPLJ110Scanout.lease == owner;
	const bool ok = plj110_display::pool_remove(&sPLJ110Scanout, owner, handle);
	if (ok && had && !sPLJ110Scanout.lease) {
		sPLJ110ScanoutRestore = true;
	}
	IOLockUnlock(sPLJ110ScanoutLock);
	return ok;
}

extern "C" void
plj110_scanout_owner_gone(uintptr_t owner)
{
	if (sPLJ110ScanoutOn != 1 || !owner) {
		return;
	}
	IOLockLock(sPLJ110ScanoutLock);
	const bool had = sPLJ110Scanout.lease == owner;
	plj110_display::pool_owner_gone(&sPLJ110Scanout, owner);
	if (had) {
		sPLJ110ScanoutRestore = true;
	}
	IOLockUnlock(sPLJ110ScanoutLock);
	if (had) {
		IOLog("PLJ110 SCANOUT: lease released by closing client;framebuffer takes the panel back\n");
	}
}

static void
plj110_scanout_counters(PLJ110ScanoutCounters *n)
{
	const plj110_display::ScanoutStats &s = sPLJ110Scanout.stats;
	n->queued = s.queued;
	n->flipped = s.flipped;
	n->dropped = s.dropped_failed + s.dropped_timeout + s.dropped_owner + s.refused;
	n->superseded = s.superseded;
	n->shown_handle = sPLJ110Scanout.shown_entry >= 0 ? sPLJ110Scanout.entry[sPLJ110Scanout.shown_entry].handle : 0;
}

extern "C" int
plj110_scanout_present(uintptr_t owner, uint32_t handle, uint64_t submission, uint64_t present_id,
    uint64_t target_ns, uint64_t min_duration_ns, uint64_t *display_fence, PLJ110ScanoutCounters *counters)
{
	if (sPLJ110ScanoutOn != 1) {
		return kIOReturnUnsupported;
	}
	const uint64_t now = mach_absolute_time();
	uint64_t not_before = 0, deadline = 0, span = 0;
	if (target_ns) {
		nanoseconds_to_absolutetime(target_ns, &not_before);
	}
	nanoseconds_to_absolutetime(30000000000ULL, &span);   /* NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS default */
	deadline = now + span;
	IOLockLock(sPLJ110ScanoutLock);
	if (min_duration_ns && sPLJ110ScanoutShownAt) {
		uint64_t d = 0;
		nanoseconds_to_absolutetime(min_duration_ns, &d);
		if (sPLJ110ScanoutShownAt + d > not_before) {
			not_before = sPLJ110ScanoutShownAt + d;
		}
	}
	const bool leased = sPLJ110Scanout.lease == owner;
	const bool ok = plj110_display::pool_queue(&sPLJ110Scanout, owner, handle, submission, present_id, not_before, deadline, display_fence);
	if (counters) {
		plj110_scanout_counters(counters);
	}
	const uint64_t queued = sPLJ110Scanout.stats.queued;
	IOLockUnlock(sPLJ110ScanoutLock);
	if (ok && (queued <= 4 || (queued & 1023) == 0)) {
		IOLog("PLJ110 SCANOUT: present queued=%llu handle=%u submission=%llu fence=%llu\n",
		    queued, handle, submission, display_fence ? *display_fence : 0);
	}
	return ok ? kIOReturnSuccess : leased ? kIOReturnNoResources : kIOReturnNotPermitted;
}

extern "C" void
plj110_scanout_timeline(uint64_t *shown_fence, uint64_t *gpu_timestamp)
{
	*shown_fence = *gpu_timestamp = 0;
	if (sPLJ110ScanoutOn != 1) {
		return;
	}
	IOLockLock(sPLJ110ScanoutLock);
	*shown_fence = sPLJ110Scanout.shown_fence;
	*gpu_timestamp = sPLJ110Scanout.shown_timestamp;
	IOLockUnlock(sPLJ110ScanoutLock);
}

static bool
plj110_scanout_state(uintptr_t owner, uint64_t *completed, bool *failed)
{
	return plj110_render_context_state(owner, completed, failed);
}

/* vsyncFired (workloop). Returns true while a client holds the panel. */
static bool
plj110_scanout_tick(AppleCLCD *fb)
{
	if (sPLJ110ScanoutOn != 1) {
		return false;
	}
	IOLockLock(fb->fLock);
	const bool busy = fb->fPLJ110SubmitPending || fb->fPowerOff;
	IOLockUnlock(fb->fLock);
	IOLockLock(sPLJ110ScanoutLock);
	const bool leased = sPLJ110Scanout.lease != 0;
	const bool restore = sPLJ110ScanoutRestore && !leased;
	int armed = sPLJ110Scanout.armed_entry;
	IOLockUnlock(sPLJ110ScanoutLock);
	if (busy) {
		return leased;
	}
	if (restore) {
		/* The canonical slot keeps the framebuffer's own last composition. */
		if (plj110_lk_gui_busy() == 0 && plj110_lk_gui_target_pa(0xfc910000ULL) && plj110_lk_gui_present() == 1) {
			IOLockLock(sPLJ110ScanoutLock);
			sPLJ110ScanoutRestore = false;
			sPLJ110Scanout.shown_entry = -1;
			IOLockUnlock(sPLJ110ScanoutLock);
		}
		return false;
	}
	if (!leased) {
		return false;
	}
	if (armed >= 0) {
		const int r = plj110_lk_gui_present();   /* second phase: starts on a fresh TE */
		if (r != 0) {
			IOLockLock(sPLJ110ScanoutLock);
			if (sPLJ110Scanout.armed_entry == armed) {
				if (r == 1) {
					plj110_display::pool_shown(&sPLJ110Scanout, armed, sPLJ110Scanout.armed_fence, sPLJ110Scanout.armed_timestamp);
					sPLJ110ScanoutShownAt = mach_absolute_time();
				} else {
					sPLJ110Scanout.stats.dropped_failed++;
				}
				sPLJ110Scanout.armed_entry = -1;
			}
			const uint64_t flips = sPLJ110Scanout.stats.flipped;
			IOLockUnlock(sPLJ110ScanoutLock);
			if (r == 1 && (flips <= 4 || (flips & 1023) == 0)) {
				IOLog("PLJ110 SCANOUT: flip %llu started (entry %d) skipped_ca_swaps=%llu\n", flips, armed, sPLJ110ScanoutSkipped);
			}
		}
		return true;
	}
	if (plj110_lk_gui_busy() != 0) {
		return true;
	}
	uint64_t fence = 0;
	IOLockLock(sPLJ110ScanoutLock);
	const int e = plj110_display::pool_service(&sPLJ110Scanout, mach_absolute_time(), plj110_scanout_state, &fence);
	if (e >= 0) {
		if (plj110_lk_gui_target_pa(sPLJ110Scanout.entry[e].phys)) {
			sPLJ110Scanout.armed_entry = e;
			sPLJ110Scanout.armed_fence = fence;
			sPLJ110Scanout.armed_timestamp = 0;
		} else {
			sPLJ110Scanout.stats.dropped_failed++;
		}
	}
	armed = sPLJ110Scanout.armed_entry;
	IOLockUnlock(sPLJ110ScanoutLock);
	if (armed >= 0) {
		/* Frame timeline value: GPU time at which the frame's final submission was seen complete. */
		uint64_t ts = 0;
		(void)plj110_render_gpu_timestamp(&ts);
		IOLockLock(sPLJ110ScanoutLock);
		if (sPLJ110Scanout.armed_entry == armed) {
			sPLJ110Scanout.armed_timestamp = ts;
		}
		IOLockUnlock(sPLJ110ScanoutLock);
		(void)plj110_lk_gui_present();   /* first phase: discard stale TE, arm */
	}
	return true;
}

static void
plj110_scanout_note_skip(void)
{
	sPLJ110ScanoutSkipped++;   /* workloop only */
}

static bool
plj110_scanout_leased(void)
{
	if (sPLJ110ScanoutOn != 1) {
		return false;
	}
	IOLockLock(sPLJ110ScanoutLock);
	const bool leased = sPLJ110Scanout.lease != 0 || sPLJ110ScanoutRestore;
	IOLockUnlock(sPLJ110ScanoutLock);
	return leased;
}

/*
 * topaz: a swap that shows one full-screen surface from the scanout pool is
 * presented by pointing the MDP at it (no 10 MB CPU copy). Returns false to
 * fall back to the copy path.
 */
bool
AppleCLCD::directPresent(const uint8_t *rec)
{
	if (fVig0 == NULL) {
		return false;
	}
	uint32_t mask = get32(rec, 0x104), layer = 32, n = 0;
	for (uint32_t i = 0; i < PLJ110_FB_LAYERS; i++) {
		if ((mask & (1u << i)) && get32(rec, 0x54 + 4 * i) != 0) {
			layer = i;
			n++;
		}
	}
	if (n != 1) {
		return false;
	}
	PLJ110Surface *s = plj110_surface_copy(get32(rec, 0x54 + 4 * layer));
	if (s == NULL) {
		return false;
	}
	bool ok = false;
	plj110_display::Surface surface = {
		.scanout_phys = s->scanoutPhys,
		.offset = s->offset,
		.memory_length = s->memory ? s->memory->getLength() : 0,
		.kernel_address = 0,
		.pixel_format = s->pixelFormat,
		.bytes_per_element = s->bytesPerElement,
		.element_width = s->elementWidth,
		.element_height = s->elementHeight,
		.width = s->width,
		.height = s->height,
		.bytes_per_row = s->bytesPerRow,
	};
	plj110_display::Scanout scanout;
	if (plj110_display::validate(surface, true, fWidth, fHeight, fLogicalW, fLogicalH,
	    fOffX, fOffY, &scanout, NULL)) {
		const uintptr_t va = s->kernelAddress();
		plj110_surface_cpu_acquire(s);   /* plj110lc: GPU output becomes CPU-visible */
		if (va != 0) {
			plj110_display::mapped_addresses(surface, va, &scanout);
			/*
			 * Copy into our back buffer and flip: CoreAnimation may start the
			 * next frame in this surface at once, so scanning it directly let
			 * the panel show frames half drawn. Cached to cached, a few ms.
			 */
			if (fFlip[0] != NULL) {
				flipFrom((const uint8_t *)scanout.kernel_address, scanout.stride);
			} else {
				plj110_dcache_clean((vm_offset_t)scanout.cache_address, (unsigned)((uint64_t)fHeight * scanout.stride));
				scanFrom(scanout.phys, scanout.stride);
			}
			ok = true;
			IOLockLock(fLock);
			if (fLastSurf != s) {
				s->retain();
				if (fLastSurf != NULL) {
					fLastSurf->release();
				}
				fLastSurf = s;
			}
			fLastVA = (const uint8_t *)scanout.kernel_address;
			fLastStride = scanout.stride;
			IOLockUnlock(fLock);
		}
	}
	s->release();
	return ok;
}

/*
 * PLJ110 layer drawing. IOMFB layers are stacked bottom-up by index; CoreAnimation
 * surfaces carry premultiplied alpha. The bottom drawn layer is copied as is
 * (premultiplied over black is the same pixels); upper layers are blended.
 * Source formats other than BGRA are converted or refused rather than copied
 * as if they were BGRA. plj110fb_blend=0 restores the old opaque copies.
 * The primitives live in PLJ110DisplayBackend.inc; the call sites below keep their
 * previous names and argument order so this extraction changes no behavior.
 */
enum {
	PLJ110_FMT_BGRA = plj110_display::FormatBGRA,
	PLJ110_FMT_RGBA = plj110_display::FormatRGBA,
	PLJ110_FMT_ARGB = plj110_display::FormatARGB,
	PLJ110_FMT_UNSUPPORTED = plj110_display::FormatUnsupported,
};

static int
plj110_layer_format(uint32_t format)
{
	return (int)plj110_display::format(format);
}

static bool
plj110_blend_enabled(void)
{
	return plj110_display::blend_enabled();
}

static void
plj110_layer_row(uint8_t *dst, const uint8_t *src, uint32_t count, int format, bool blend)
{
	plj110_display::row(dst, src, count, (plj110_display::Format)format, blend);
}

static void
plj110_layer_scaled(uint8_t *dst, uint32_t dstStride, uint32_t panelW, uint32_t panelH,
    const uint8_t *src, uint32_t srcStride, int32_t sx, int32_t sy, int32_t sw, int32_t sh,
    int32_t dx, int32_t dy, int32_t dw, int32_t dh, int format, bool blend)
{
	plj110_display::scaled(dst, dstStride, panelW, panelH, src, srcStride, sx, sy, sw, sh,
	    dx, dy, dw, dh, (plj110_display::Format)format, blend);
}

/* Only plj110_fill=1 enters this path. The rest of the presenter stays byte-for-
 * byte on its old policy. Holds, GPU completion fences and the shown/pending
 * slot exclusion have already been applied by plj110TryPresentLocked(). */
/* Zero-copy present (default on, plj110_zero_copy=0 opts out): a lone
 * fullscreen CA primary whose surface got contiguous scanoutPhys memory
 * (geometry registered in start) is fetched by EXDMA directly, centred:
 * SRC_SIZE 1254x2760 at dst_x=1 with the bound blender mirrored, ROI
 * stays 1256x2760 (vendor semantics; row padding blackened once per
 * surface as belt-and-braces), still 1:1. Lifetime is the existing swap hold: the surface counts in use
 * from SwapEnd until one vsync after replacement, so CA does not render
 * into it while the panel pushes it; we additionally refuse while a
 * newer GPU writer is still in flight on it. Any refusal falls back to
 * the unchanged copy present. Cache clean to PoC replaces the copy and
 * the whole-surface civac acquire. */
/* One line per refusal kind for the first 4, then every 2048th:
 * the copy fallback is silent otherwise (r2199: zero_copy=0 for a whole
 * boot with no indication which check refused). */
static void
plj110_zero_refused(const char *why, uint32_t id0, uint32_t id1, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	static uint32_t told;
	uint32_t n = __atomic_add_fetch(&told, 1, __ATOMIC_RELAXED);
	if (n <= 24 || (n & 2047) == 0)
		IOLog("PLJ110 ZERO-COPY refused #%u: %s id0=%u id1=%u a=%llx b=%llx c=%llx d=%llx\n",
		    n, why, id0, id1, a, b, c, d);
}

bool
AppleCLCD::plj110TryZeroCopyPresent(const uint8_t *rec, uint32_t layout)
{
	if (layout != PLJ110_FILL_LAYOUT_CENTER || fPLJ110SubmitPending || fPowerOff ||
	    plj110_arg("plj110_zero_copy", 1) != 1) {
		plj110_zero_refused("state", get32(rec, 0x54), get32(rec, 0x58), layout,
		    fPLJ110SubmitPending, fPowerOff, 0);
		return false;
	}
	uint32_t id0 = get32(rec, 0x54), id1 = get32(rec, 0x58);
	if (!id0 || get32(rec, 0x5c) || get32(rec, 0x60)) {
		plj110_zero_refused("layers", id0, id1, get32(rec, 0x5c), get32(rec, 0x60), get32(rec, 0x104), 0);
		if (id1) fCadenceHwFallback++;
		return false;
	}
	/* HWCOMPOSE: layer0 EXDMA3 + layer1 EXDMA4/BLENDER2, both fullscreen
	 * 1:1 BGRA contiguous; anything else whole-frame CPU fallback. */
	const unsigned nlayers = id1 ? 2 : 1;
	for (unsigned li = 0; li < nlayers; li++) {
		const uint8_t *a = rec + 0x64 + 0x18 * li, *b = rec + 0xc4 + 0x18 * li;
		if ((int32_t)get32(a, 0) || (int32_t)get32(a, 4) || (int32_t)get32(b, 0) || (int32_t)get32(b, 4) ||
		    (int32_t)get32(a, 8) != (int32_t)fLogicalW || (int32_t)get32(a, 12) != (int32_t)fLogicalH ||
		    (int32_t)get32(b, 8) != (int32_t)fLogicalW || (int32_t)get32(b, 12) != (int32_t)fLogicalH) {
			plj110_zero_refused("rect", id0, id1, li,
			    ((uint64_t)get32(a, 0) << 32) | get32(a, 4), ((uint64_t)get32(a, 8) << 32) | get32(a, 12),
			    ((uint64_t)get32(b, 8) << 32) | get32(b, 12));
			if (id1) fCadenceHwFallback++;
			return false;
		}
	}
	PLJ110Surface *surf[2] = { plj110_surface_copy(id0), id1 ? plj110_surface_copy(id1) : NULL };
	if (surf[0] == NULL || (id1 && surf[1] == NULL)) {
		plj110_zero_refused("lookup", id0, id1, surf[0] != NULL, surf[1] != NULL, 0, 0);
		if (surf[0]) surf[0]->release();
		if (surf[1]) surf[1]->release();
		if (id1) fCadenceHwFallback++;
		return false;
	}
	bool ok = false;
	uint64_t pas[2] = {0, 0};
	bool valid = true;
	for (unsigned li = 0; li < nlayers && valid; li++) {
		PLJ110Surface *s = surf[li];
		uint32_t id = li ? id1 : id0;
		const plj110_surface_plane &plane = s->planes[0];
		valid = s->scanoutPhys && !s->wrapped && s->width == fLogicalW && s->height == fLogicalH &&
		    s->bytesPerElement == 4 && s->planeCount == 1 &&
		    (s->pixelFormat == 0x26424741 || plj110_display::format(s->pixelFormat) == plj110_display::FormatBGRA) &&
		    plane.width == s->width && plane.height == s->height && plane.bytesPerRow == 5120 &&
		    plane.bytesPerElement == 4 && plane.elementWidth == 1 && plane.elementHeight == 1 &&
		    s->memory != NULL && s->kernelAddress() != 0 &&
		    (uint64_t)plane.offset + 5120ULL * PLJ110_CANVAS_H <= s->memory->getLength() &&
		    (!plj110_render_async_on() ||
		     plj110_surface_gpu_queued_seq(id) <= plj110_render_async_completed());
		pas[li] = s->scanoutPhys + plane.offset;
		valid = valid && (pas[li] & 15u) == 0;
		if (!valid) {
			const uint64_t len = s->memory != NULL ? s->memory->getLength() : 0;
			const uint64_t queued = plj110_surface_gpu_queued_seq(id);
			const uint64_t done = plj110_render_async_completed();
			plj110_zero_refused("surface", id0, id1,
			    s->scanoutPhys,
			    ((uint64_t)li << 60) | ((uint64_t)s->wrapped << 56) | ((uint64_t)s->planeCount << 48) |
			        ((uint64_t)s->bytesPerElement << 40) | ((uint64_t)s->width << 20) | s->height,
			    ((uint64_t)s->pixelFormat << 32) | ((uint64_t)plane.bytesPerRow << 16) |
			        ((uint64_t)plane.width & 0xffff),
			    ((uint64_t)plane.offset << 40) | (len & 0xffffffffffull) |
			        (plj110_render_async_on() && queued > done ? (1ull << 63) : 0));
		}
	}
	if (valid && nlayers == 2 && pas[0] == pas[1]) {
		plj110_zero_refused("alias", id0, id1, pas[0], pas[1], 0, 0);
		valid = false;
	}
	if (valid) {
		uint64_t began = mach_absolute_time();
		for (unsigned li = 0; li < nlayers; li++) {
			PLJ110Surface *s = surf[li];
			uintptr_t va = s->kernelAddress();
			const plj110_surface_plane &plane = s->planes[0];
			if (li == 0) {
				static uint64_t blackened[4];
				bool seen = false;
				for (unsigned i = 0; i < 4; i++) seen |= blackened[i] == pas[0];
				if (!seen) {
					for (uint32_t y = 0; y < PLJ110_CANVAS_H; y++) {
						uint32_t *pad = (uint32_t *)(va + plane.offset + (uint64_t)y * 5120 + PLJ110_CANVAS_W * 4);
						pad[0] = pad[1] = 0xff000000u;
					}
					memmove(&blackened[1], &blackened[0], sizeof(blackened) - sizeof(blackened[0]));
					blackened[0] = pas[0];
				}
			}
			uintptr_t acquire_va = 0;
			uint64_t acquire_len = 0;
			(void)plj110_surface_cpu_acquire_claim(s, &acquire_va, &acquire_len);
			plj110_dcache_clean((vm_offset_t)(va + plane.offset), 5120u * PLJ110_CANVAS_H);
		}
		__asm__ volatile("dsb sy" ::: "memory");
		bool queued = nlayers == 2 ? plj110QueuePresentSurfaces(pas[0], pas[1])
		                           : plj110QueuePresentSurface(pas[0]);
		if (queued) {
			uint64_t ns = 0;
			absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
			fCadenceZeroNs += ns;
			fCadenceZeroCopy++;
			if (nlayers == 2) fCadenceHwCompose++;
			fPLJ110ZeroFrame = true;
			fPLJ110FillCanvasStale = true;
			fPLJ110FillCanvasSeedable = false;
			if (fPLJ110ZeroSurf != surf[0]) {
				surf[0]->retain();
				if (fPLJ110ZeroSurf != NULL) fPLJ110ZeroSurf->release();
				fPLJ110ZeroSurf = surf[0];
			}
			PLJ110Surface *ns1 = nlayers == 2 ? surf[1] : NULL;
			if (fPLJ110ZeroSurf1 != ns1) {
				if (ns1) ns1->retain();
				if (fPLJ110ZeroSurf1 != NULL) fPLJ110ZeroSurf1->release();
				fPLJ110ZeroSurf1 = ns1;
			}
			if (!fPLJ110SubmitPending) plj110CommitScanoutHold(fPLJ110PendSlot);
			static uint64_t told;
			if (++told <= 8 || (told & 1023) == 0) {
				IOLog("PLJ110 %s: present #%llu layers=%u id0=%u id1=%u pa0=%llx pa1=%llx clean_us=%llu;EXDMA fetches CA surface, no CPU copy\n",
				    nlayers == 2 ? "HWCOMPOSE" : "ZERO-COPY", told, nlayers, id0, id1, pas[0], pas[1], ns / 1000);
			}
			ok = true;
		} else {
			plj110_zero_refused("queue", id0, id1, pas[0], pas[1], nlayers, (uint64_t)plj110_queue_why);
			if (id1) fCadenceHwFallback++;
		}
	} else if (id1) {
		fCadenceHwFallback++;
	}
	surf[0]->release();
	if (surf[1]) surf[1]->release();
	return ok;
}

void
AppleCLCD::presentFill(const uint8_t *rec)
{
	if (!fConsolePaused) {
		fConsolePaused = true;
		int force_console = 0;
		PE_parse_boot_argn("plj110fb_console", &force_console, sizeof(force_console));
		if (!force_console) plj110_console_muted = 1;
		IOLog("PLJ110 DISPLAY FILL: GUI takeover;logical canvas retained independently of panel/fade\n");
	}
	uint8_t *canvas = (uint8_t *)fPLJ110FillCanvas->getBytesNoCopy();
	uint32_t mask = get32(rec, 0x104);
	const bool dbl = fPLJ110DoubleFrame && fPLJ110Double;
	const unsigned shown = plj110_lk_gui_shown();
	const unsigned slot = !dbl ? 0 : fPLJ110SubmitPending ? fPLJ110PendSlot : (shown == 2 ? 0 : 2);
	uint8_t *panel = slot == 2 ? fPLJ110Slot2 : (uint8_t *)fPixels;
	const uint32_t layout = plj110_fill_layout_get();
	const bool fuse_enabled = __atomic_load_n(&sPLJ110FillFused, __ATOMIC_RELAXED) != 0;
	const bool fuse_center = layout == PLJ110_FILL_LAYOUT_CENTER && fuse_enabled;
	const bool fuse_stretch = layout == PLJ110_FILL_LAYOUT_STRETCH && fuse_enabled;
	bool center_fused = false;
	bool stretch_fused = false;
	bool center_edges_done = false;	/* copy bands wrote the edge columns */
	const uint8_t *fused_src = nullptr;	/* serial fused source, for edges */
	uint32_t fused_src_stride = 0;
	const bool sample_next = (plj110_fb_present_seq + 1 <= 12) || ((plj110_fb_present_seq + 1) % (fTickHz * 2) == 0);
	struct plj110_fb_sample fused_sample = {};
	bool has_fused_sample = false;
	if (plj110TryZeroCopyPresent(rec, layout)) {
		return;
	}
	fCadenceZeroFallback++;
	/* Exactly the legacy removal rule; mask is a changed-layer mask, not an
	 * enable mask. Other retained layers are still drawn from the swap record. */
	if ((mask & 1u) && get32(rec, 0x54) == 0) {
		bzero(canvas, (size_t)fRowBytes * fLogicalH);
		fPLJ110FillCanvasStale = false;
		fPLJ110FillCanvasSeedable = false;
	}
	bool first = true;
	unsigned drawn = 0, refused = 0;
	const bool blend_enabled = plj110_blend_enabled();
	for (uint32_t layer = 0; layer < PLJ110_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		if (!id) continue;
		PLJ110Surface *s = plj110_surface_copy(id);
		if (s == NULL) { refused++; continue; }
		uintptr_t src = s->kernelAddress();
		const uint8_t *a = rec + 0x64 + 16 * layer, *b = rec + 0xc4 + 16 * layer;
		int32_t dw = (int32_t)get32(b, 8), dh = (int32_t)get32(b, 12);
		if (dw <= 0 || dh <= 0) { dw = (int32_t)s->width; dh = (int32_t)s->height; }
		int32_t sw = (int32_t)get32(a, 8), sh = (int32_t)get32(a, 12);
		if (sw <= 0 || sh <= 0) { sw = dw; sh = dh; }
		plj110_display::Surface surface = {
			.scanout_phys = 0, .offset = s->offset,
			.memory_length = s->memory ? s->memory->getLength() : 0,
			.kernel_address = src, .pixel_format = s->pixelFormat,
			.bytes_per_element = s->bytesPerElement ? s->bytesPerElement : 4u,
			.element_width = s->elementWidth, .element_height = s->elementHeight,
			.width = s->width, .height = s->height, .bytes_per_row = s->bytesPerRow,
		};
		plj110_display::Format fmt = blend_enabled ? plj110_display::format(s->pixelFormat) : plj110_display::FormatBGRA;
		/* 24A446 CA tags its primary '&BGA'. NativeV2 imports the single
		 * plane as a linear BGRA8Unorm render target (r44 passes 23-26).
		 * This is specific to our producer, not a generic compressed decoder.
		 * draw_canvas still validates element geometry, stride and bounds. */
		if (fmt == plj110_display::FormatUnsupported && s->pixelFormat == 0x26424741 &&
		    layer == 0 && !s->wrapped && s->planeCount == 1 &&
		    s->width == fLogicalW && s->height == fLogicalH &&
		    plj110_arg("plj110_metal_native", 0) == 1) {
			/* PLJ110NMV2Resources imports plane zero whenever planeCount != 0.
			 * The allocation's default row pitch can differ from the plane's. */
			const plj110_surface_plane &plane = s->planes[0];
			if (plane.width == s->width && plane.height == s->height &&
			    plane.bytesPerElement == 4 && plane.elementWidth == 1 && plane.elementHeight == 1) {
				surface.offset = plane.offset;
				surface.bytes_per_row = plane.bytesPerRow;
				fmt = plj110_display::FormatBGRA;
			}
		}
		const int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		const int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		/* Only a lone fullscreen BGRA primary replaces every logical pixel.
		 * Preserve the retained canvas for the next clipped or blended swap. */
		const bool lone_fullscreen_bgra = layer == 0 && fmt == plj110_display::FormatBGRA &&
		    !get32(rec, 0x58) && !get32(rec, 0x5c) && !get32(rec, 0x60) &&
		    !s->wrapped && !s->scanoutPhys && src != fPixels && src != (uintptr_t)fPLJ110Slot2 &&
		    sx == 0 && sy == 0 && dx == 0 && dy == 0 &&
		    sw == (int32_t)fLogicalW && dw == sw && sh == (int32_t)fLogicalH && dh == sh;
		uint8_t *panel_content = nullptr;
		if (fuse_center && lone_fullscreen_bgra) {
			panel_content = panel + (uint64_t)PLJ110_FILL_CENTER_Y * fRowBytes + PLJ110_FILL_CENTER_X * 4;
		}
		/* Parallel copy only for the steady-state fused frame, and not on
		 * sample frames (the sampler reads the source on this thread).
		 * Claim the CPU acquire for per-band discharge; all other layers
		 * acquire serially here, before the sample/draw reads below. */
		const bool want_parallel = PLJ110_CENTER_NATIVE && panel_content != nullptr && !sample_next &&
		    src != 0 && surface.bytes_per_element == 4 &&
		    surface.element_width == 1 && surface.element_height == 1 &&
		    surface.bytes_per_row >= fLogicalW * 4 &&
		    surface.offset <= surface.memory_length &&
		    (uint64_t)(fLogicalH - 1) * surface.bytes_per_row + (uint64_t)fLogicalW * 4 <=
		        surface.memory_length - surface.offset;
		uintptr_t acquire_va = 0;
		uint64_t acquire_length = 0;
		bool acquire_claimed = false;
		if (want_parallel)
			acquire_claimed = plj110_surface_cpu_acquire_claim(s, &acquire_va, &acquire_length);
		else
			plj110_surface_cpu_acquire(s);
		/* Sample the same mapping and row pitch that draw_canvas consumes. */
		if ((plj110_fb_present_seq + 1 <= 12 || (plj110_fb_present_seq + 1) % (fTickHz * 2) == 0) && src != 0 &&
		    s->bytesPerElement == 4 && surface.bytes_per_row >= s->width * 4 &&
		    (uint64_t)surface.offset + (uint64_t)surface.bytes_per_row * s->height <= surface.memory_length) {
			struct plj110_fb_sample z = plj110_fb_sample_grid((const uint8_t *)(src + surface.offset), s->width, s->height, surface.bytes_per_row, 32);
			IOLog("PLJ110 FILL source: seq=%llu layer=%u id=%u %ux%u bpr=%u root_bpr=%u offset=%llu fmt=%08x sample=%u nonblack=%u opaque=%u checksum=%08x src=(%d,%d %dx%d) dst=(%d,%d %dx%d)\n",
			    plj110_fb_present_seq + 1, layer, id, s->width, s->height, surface.bytes_per_row, s->bytesPerRow, surface.offset, s->pixelFormat, z.samples, z.nonblack, z.opaque, z.checksum,
			    (int32_t)get32(a, 0), (int32_t)get32(a, 4), sw, sh, (int32_t)get32(b, 0), (int32_t)get32(b, 4), dw, dh);
		}
		bool ok = false;
		if (fuse_stretch && lone_fullscreen_bgra && src != 0 &&
		    surface.bytes_per_element == 4 && surface.element_width == 1 && surface.element_height == 1 &&
		    surface.width >= fLogicalW && surface.height >= fLogicalH &&
		    (uint64_t)surface.bytes_per_row >= (uint64_t)fLogicalW * 4 &&
		    surface.offset <= surface.memory_length &&
		    (uint64_t)(fLogicalH - 1) * surface.bytes_per_row + (uint64_t)fLogicalW * 4 <=
		        surface.memory_length - surface.offset) {
			const uint8_t *surface_pixels = (const uint8_t *)(src + surface.offset);
			plj110_fill_expand_runs(panel, fRowBytes, surface_pixels, surface.bytes_per_row,
			    fPLJ110FillColumns, fPLJ110FillRows, fPLJ110FillRuns, fPLJ110FillRunCount);
			if (sample_next) {
				fused_sample = plj110_fb_sample_grid(surface_pixels, fLogicalW, fLogicalH, surface.bytes_per_row, 32);
				has_fused_sample = true;
			}
			stretch_fused = true;
			fPLJ110FillCanvasStale = true;
			fPLJ110FillCanvasSeedable = false; /* expanded panel must not seed canvas */
			ok = true;
		} else {
			if (fPLJ110FillCanvasStale && !panel_content) {
				/* A clipped/blended swap reads the retained canvas. Reseed
				 * it once from the shown slot (the last fused frame)
				 * instead of writing it on every fused present. */
				if (fPLJ110ZeroSurf != NULL && fPLJ110ZeroSurf->kernelAddress() != 0) {
					/* Last shown frame was zero-copy: reseed the retained
					 * canvas from that surface instead of a panel slot. */
					const uint8_t *zsrc = (const uint8_t *)(fPLJ110ZeroSurf->kernelAddress() +
					    fPLJ110ZeroSurf->planes[0].offset);
					for (uint32_t y = 0; y < fLogicalH; y++)
						memcpy(canvas + (uint64_t)y * fRowBytes,
						    zsrc + (uint64_t)y * 5120, (size_t)fLogicalW * 4);
				} else if (fPLJ110FillCanvasSeedable) {
					const uint8_t *shown = plj110_lk_gui_shown() == 2 && fPLJ110Slot2 != NULL
					    ? fPLJ110Slot2 : (const uint8_t *)fPixels;
					for (uint32_t y = 0; y < fLogicalH; y++)
						memcpy(canvas + (uint64_t)y * fRowBytes,
						    shown + (uint64_t)(y + PLJ110_FILL_CENTER_Y) * fRowBytes + PLJ110_FILL_CENTER_X * 4,
						    (size_t)fLogicalW * 4);
				} else if (!lone_fullscreen_bgra) {
					bzero(canvas, (size_t)fRowBytes * fLogicalH);
				}
				fPLJ110FillCanvasStale = false;
				fPLJ110FillCanvasSeedable = false;
			}
			/* Lone fullscreen fused: panel slot only, canvas goes stale.
			 * Steady state copies in parallel bands (interior + edges);
			 * any refusal discharges the claimed acquire serially and
			 * falls through to the unchanged draw_canvas copy. */
			bool parallel_done = false;
			if (want_parallel) {
				parallel_done = plj110_present_copy_parallel(panel, fRowBytes,
				    (const uint8_t *)(src + surface.offset), surface.bytes_per_row,
				    fLogicalW, fLogicalH, acquire_claimed, acquire_va, acquire_length);
				if (parallel_done) {
					ok = true;
					center_fused = true;
					center_edges_done = true;
					fPLJ110FillCanvasStale = true;
					fPLJ110FillCanvasSeedable = true;
				} else {
					plj110_copy_fallbacks++;
					if (acquire_claimed)
						plj110_surface_cpu_invalidate_range(acquire_va, acquire_length);
				}
			}
			if (!parallel_done)
			ok = plj110_display::draw_canvas(panel_content ? nullptr : canvas,
			    fRowBytes, fLogicalW, fLogicalH, surface,
			    sx, sy, sw, sh, dx, dy, dw, dh, fmt, !first && blend_enabled, panel_content);
			center_fused |= ok && panel_content;
			if (ok && panel_content && !parallel_done) {
				fused_src = (const uint8_t *)(src + surface.offset);
				fused_src_stride = surface.bytes_per_row;
			}
			if (ok && panel_content) {
				fPLJ110FillCanvasStale = true;
				fPLJ110FillCanvasSeedable = true;
			} else if (!ok && panel_content && fPLJ110FillCanvasSeedable) {
				/* Fused draw refused: centre present falls back to the
				 * canvas, so reseed it from the shown slot first. */
				const uint8_t *shown = plj110_lk_gui_shown() == 2 && fPLJ110Slot2 != NULL
				    ? fPLJ110Slot2 : (const uint8_t *)fPixels;
				for (uint32_t y = 0; y < fLogicalH; y++)
					memcpy(canvas + (uint64_t)y * fRowBytes,
					    shown + (uint64_t)(y + PLJ110_FILL_CENTER_Y) * fRowBytes + PLJ110_FILL_CENTER_X * 4,
					    (size_t)fLogicalW * 4);
				fPLJ110FillCanvasStale = false;
				fPLJ110FillCanvasSeedable = false;
			}
		}
		if (ok) { first = false; drawn++; } else refused++;
		s->release();
	}
	if (layout == PLJ110_FILL_LAYOUT_CENTER) {
		if (center_fused) fCadenceCenterFused++;
#if PLJ110_CENTER_NATIVE
		if (center_edges_done) {
			/* Copy bands already wrote interior and both edge columns. */
		} else if (center_fused && fused_src != nullptr) {
			/* Serial fused: edges from the source surface, not read
			 * back from the write-combined panel slot. */
			plj110_center_edges_from_source(panel, fRowBytes,
			    fused_src, fused_src_stride, 0, fLogicalH);
		} else
#endif
		plj110_center_present(panel, fRowBytes, canvas, fRowBytes, center_fused);
	} else if (stretch_fused) {
		fCadenceCenterFused++;
	} else {
		plj110_fill_expand_runs(panel, fRowBytes, canvas, fRowBytes,
		    fPLJ110FillColumns, fPLJ110FillRows, fPLJ110FillRuns, fPLJ110FillRunCount);
	}
	/* WC stores must finish before the existing LK fresh-TE submit. */
	__asm__ volatile("dsb sy" ::: "memory");
	plj110QueuePresent(slot);
	const bool sample_frame = plj110_fb_present_seq <= 12 || plj110_fb_present_seq % (fTickHz * 2) == 0;
	if (layout == PLJ110_FILL_LAYOUT_CENTER && sample_frame) {
#if PLJ110_CENTER_NATIVE
		/* Compare the duplicated outer columns to the logical content.
		 * A fused present leaves the canvas stale; sample the panel then. */
		static const uint32_t rows[] = {0, PLJ110_PANEL_H / 2, PLJ110_PANEL_H - 1};
		unsigned mismatches = 0;
		for (uint32_t y : rows) {
			const uint64_t offset = (uint64_t)y * fRowBytes;
			const auto *actual = (const volatile uint32_t *)(panel + offset);
			const auto *expected = (const uint32_t *)(fPLJ110FillCanvasStale
				? panel + offset + PLJ110_FILL_CENTER_X * 4 : canvas + offset);
			mismatches += actual[0] != expected[0];
			mismatches += actual[PLJ110_PANEL_W - 1] != expected[PLJ110_CANVAS_W - 1];
		}
		IOLog("PLJ110 DISPLAY EDGE: slot=%u samples=6 mismatches=%u console_muted=%d\n",
		    slot, mismatches, plj110_console_muted);
#else
		/* Sample each black margin in the CPU mapping of the submitted slot. */
		static const uint32_t points[][2] = {
			{PLJ110_PANEL_W / 2, PLJ110_FILL_CENTER_Y / 2},
			{PLJ110_PANEL_W / 2, PLJ110_PANEL_H - 1 - PLJ110_FILL_CENTER_Y / 2},
			{PLJ110_FILL_CENTER_X / 2, PLJ110_PANEL_H / 2},
			{PLJ110_PANEL_W - 1 - PLJ110_FILL_CENTER_X / 2, PLJ110_PANEL_H / 2},
		};
		unsigned mismatches = 0;
		for (const auto &point : points) {
			const auto *pixel = (const volatile uint32_t *)(panel +
			    (uint64_t)point[1] * fRowBytes + point[0] * 4);
			mismatches += *pixel != PLJ110_FILL_BORDER_PIXEL;
		}
		IOLog("PLJ110 DISPLAY BORDER: slot=%u samples=4 mismatches=%u console_muted=%d\n",
		    slot, mismatches, plj110_console_muted);
#endif
	}
	if (sample_frame) {
		IOLog("PLJ110 FILL frame: seq=%llu drawn=%u refused=%u slot=%u logical=%ux%u physical=%ux%u layout=%u(%s)\n",
		    plj110_fb_present_seq, drawn, refused, slot,
		    PLJ110_CANVAS_W, PLJ110_CANVAS_H, PLJ110_PANEL_W, PLJ110_PANEL_H, layout,
		    layout == PLJ110_FILL_LAYOUT_CENTER ? "point" : "stretch");
		{   /* 529: unconditional (was plj110vf only) */
			struct plj110_fb_sample z = has_fused_sample
			    ? fused_sample
			    : plj110_fb_sample_grid(fPLJ110FillCanvasStale
				? panel + (uint64_t)PLJ110_FILL_CENTER_Y * fRowBytes + PLJ110_FILL_CENTER_X * 4
				: canvas, fLogicalW, fLogicalH, fRowBytes, 32);
			IOLog("PLJ110 FILL canvas: sample=%u nonblack=%u opaque=%u checksum=%08x\n", z.samples, z.nonblack, z.opaque, z.checksum);
		}
	}
}


void
AppleCLCD::present(const uint8_t *rec)
{
	if (plj110_board()) {static unsigned entered; if (entered++ < 2) {
		if (fPLJ110Fill) IOLog("PLJ110 DISPLAY: fill present entered;CPU logical composition, no staged bypass\n");
		else IOLog("PLJ110 DISPLAY: pan168 present entered;CPU first-frame,staged GPU output opt-in\n");
	}}
	uint32_t mask = get32(rec, 0x104);
	bool plj110_probe = false;
	if (plj110_board()) {
		uint64_t seq = ++plj110_fb_present_seq;
		plj110_probe = seq <= 8 || seq % (fTickHz * 2) == 0;
	}
	static int console_only = -1;

	/* boot-arg plj110fb_console=1: debugging, the panel keeps showing the kernel console */
	if (console_only < 0) {
		console_only = 0;
		PE_parse_boot_argn("plj110fb_console", &console_only, sizeof(console_only));
	}
	if (console_only > 0 && fConsShown) {
		(void)mask;
		return;
	}
	fConsShown = false;
	if (fPLJ110Fill) {
		presentFill(rec);
		return;
	}
	if (directPresent(rec)) {
		if (!fConsolePaused) {
			fConsolePaused = true;
			int force_console = 0;
			PE_parse_boot_argn("plj110fb_console", &force_console, sizeof(force_console));
			if (!force_console) {
				plj110_console_muted = 1;
				IOLog("PLJ110 FB: GUI takeover, text console muted\n");
				if (plj110_board_x676c() && fPixels != 0) {
					bzero((void *)fPixels, (size_t)fRowBytes * fHeight);
				}
			}
		}
		return;
	}
	IOLockLock(fLock);
	fLastVA = NULL;
	IOLockUnlock(fLock);
	/*
	 * copy path (several layers): compose into the cached back buffer and
	 * flip, like the direct path. Composing into the scanned, uncached boot
	 * framebuffer showed every multi-layer frame (dims, apps) drawn top-down.
	 */
	uint8_t *dst = fFlip[0] != NULL ? backBuffer() : (uint8_t *)fPixels;
	bool plj110_staged=false,plj110_default_surface=false;
	if(plj110_board()&&fSurface)for(unsigned layer=0;layer<PLJ110_FB_LAYERS;layer++)
		if(get32(rec,0x54+4*layer)==fSurface->id)plj110_default_surface=true;
	/* In-place userspace drawing into the default panel surface cannot be
	 * protected by this driver's swap-generation counter. Keep it on CPU. */
	if (plj110_board() && fPLJ110OwnerHeld && !plj110_render_parked() && !plj110_default_surface && fConsolePaused && !fPowerOff && dst==(uint8_t *)fPixels && plj110_lk_gui_busy()==0) {
		uint8_t *stage=plj110_desktop_frame_begin(dst,fRowBytes,fWidth,fHeight,plj110_fb_present_seq);
		if(stage) {dst=stage;plj110_staged=true;}
	}
	if (fFlip[0] == NULL && fVig0 != NULL && fScanPhys != fBootSrc) {
		scanFrom(fBootSrc, fBootStride);
	}


	if (!fConsolePaused) {
		fConsolePaused = true;
		int force_console = 0;
		PE_parse_boot_argn("plj110fb_console", &force_console, sizeof(force_console));
		if (!force_console) {
			plj110_console_muted = 1;
			IOLog("PLJ110 FB: GUI takeover, text console muted\n");
			if (plj110_board_x676c() && fPixels != 0) {
				bzero((void *)fPixels, (size_t)fRowBytes * fHeight);
			}
		}
	}

	/* PLJ110 with more than one drawable layer: compose in the cached shadow and
	 * copy it to the panel once, so blending never reads the write-combined
	 * panel. A layer that is the panel itself (userspace draws in place)
	 * makes the shadow stale, so that frame stays on the direct path. */
	uint8_t *plj110_panel = NULL;
	unsigned plj110_layers = 0;
	bool plj110_inplace = false;
	/* gpu-wait double buffer: the slot this frame goes to (0 canonical, 2 the
	 * second buffer). A queued, unstarted submit keeps its slot; otherwise the
	 * slot the panel is not fetching. */
	const bool plj110_double = plj110_board() && fPLJ110DoubleFrame && fPLJ110Double && dst == (uint8_t *)fPixels;
	const unsigned plj110_shown = plj110_board() ? plj110_lk_gui_shown() : 0;
	const unsigned plj110_slot = !plj110_double ? 0 : fPLJ110SubmitPending ? fPLJ110PendSlot : (plj110_shown == 2 ? 0 : 2);
	if (plj110_board() && !plj110_double && plj110_shown == 2 && dst == (uint8_t *)fPixels &&
	    fPLJ110Compose != NULL && fPLJ110ComposeValid) {
		/* Leaving the double path: the canonical slot is two frames old and not
		 * fetched (slot 2 is shown, and this path only runs with DSI idle). */
		memcpy((void *)fPixels, fPLJ110Compose->getBytesNoCopy(), (size_t)fRowBytes * fHeight);
		fCadenceDoubleRefresh++;
	}
	if (plj110_board() && dst != NULL && plj110_blend_enabled()) {
		for (uint32_t layer = 0; layer < PLJ110_FB_LAYERS; layer++) {
			uint32_t id = get32(rec, 0x54 + 4 * layer);
			PLJ110Surface *s = id != 0 ? plj110_surface_copy(id) : NULL;
			if (s == NULL) {
				continue;
			}
			if (s == fSurface && s->kernelAddress() == fPixels) {
				plj110_inplace = true;
			} else {
				plj110_layers++;
			}
			s->release();
		}
		if ((plj110_layers > 1 || (plj110_double && plj110_layers)) && !plj110_inplace && dst == (uint8_t *)fPixels) {
			if (fPLJ110Compose == NULL) {
				fPLJ110Compose = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
				    kIODirectionInOut, (vm_size_t)fRowBytes * fHeight, page_size);
				IOLog("PLJ110 COMPOSE: shadow %ux%u stride %u %s\n", fWidth, fHeight, fRowBytes,
				    fPLJ110Compose != NULL ? "allocated" : "allocation failed;opaque copies");
			}
			if (fPLJ110Compose != NULL) {
				uint8_t *shadow = (uint8_t *)fPLJ110Compose->getBytesNoCopy();
				if (!fPLJ110ComposeValid) {
					/* One read of the panel to keep retained pixels (the slot shown now). */
					memcpy(shadow, plj110_shown == 2 && fPLJ110Slot2 != NULL ? (const void *)fPLJ110Slot2 : (const void *)fPixels,
					    (size_t)fRowBytes * fHeight);
				}
				plj110_panel = plj110_slot == 2 ? fPLJ110Slot2 : dst;
				dst = shadow;
			}
		}
	}
	if (plj110_double && plj110_panel == NULL) {
		/* No shadow for this frame: writing the panel directly could hit the
		 * slot being fetched. Drop the frame and leave the double path. */
		if (fPLJ110Compose == NULL) fPLJ110Double = false;   /* no shadow at all: single buffer from now on */
		static unsigned told;
		if (told++ < 8) IOLog("PLJ110 DISPLAY gpu-wait: double frame dropped (layers=%u inplace=%u shadow=%p double=%u)\n",
		    plj110_layers, plj110_inplace, fPLJ110Compose, fPLJ110Double ? 1 : 0);
		return;
	}
	bool plj110_first_drawn = true;

	/*
	 * Diagnostic (plj110vf): the layer rectangles CoreAnimation presented and
	 * their union — the only damage region the kernel can observe. Logged
	 * when the set changes and every 240 identical frames so a static
	 * desktop does not fill the log. Read-only.
	 */
	if (plj110_diag_logging() && plj110_board()) {
		static uint64_t last_sig;
		static unsigned same;
		int32_t ux0 = 0x7fffffff, uy0 = 0x7fffffff;
		int32_t ux1 = -0x7fffffff, uy1 = -0x7fffffff;
		uint32_t count = 0;
		uint64_t sig = 1469598103934665603ULL;
		for (uint32_t layer = 0; layer < PLJ110_FB_LAYERS; layer++) {
			uint32_t id = get32(rec, 0x54 + 4 * layer);
			if (!(mask & (1u << layer)) || id == 0)
				continue;
			const uint8_t *b = rec + 0xc4 + 16 * layer;
			int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
			int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);
			count++;
			if (w > 0 && h > 0) {
				ux0 = MIN(ux0, dx); uy0 = MIN(uy0, dy);
				ux1 = MAX(ux1, dx + w); uy1 = MAX(uy1, dy + h);
			}
			sig = (sig ^ ((uint64_t)id << 32 | layer)) * 1099511628211ULL;
			sig = (sig ^ ((uint64_t)(uint32_t)dx << 32 | (uint32_t)dy)) * 1099511628211ULL;
			sig = (sig ^ ((uint64_t)(uint32_t)w << 32 | (uint32_t)h)) * 1099511628211ULL;
		}
		if (count == 0) {
			ux0 = uy0 = ux1 = uy1 = 0;
		}
		sig = (sig ^ mask) * 1099511628211ULL;
		sig = (sig ^ get32(rec, 0x50)) * 1099511628211ULL;
		if (sig != last_sig || ++same >= 240) {
			const bool covers = count != 0 && ux0 <= 0 && uy0 <= 0 &&
			    ux1 >= (int32_t)fLogicalW && uy1 >= (int32_t)fLogicalH;
			IOLog("PLJ110 DAMAGE: seq=%llu id=%u layers=%u union=%d,%d,%dx%d panel=%ux%u covers=%u mask=%08x\n",
			    plj110_fb_present_seq, get32(rec, 0x50), count, ux0, uy0, ux1 - ux0, uy1 - uy0,
			    fLogicalW, fLogicalH, covers, mask);
			for (uint32_t layer = 0; layer < PLJ110_FB_LAYERS; layer++) {
				uint32_t id = get32(rec, 0x54 + 4 * layer);
				if (!(mask & (1u << layer)) || id == 0)
					continue;
				const uint8_t *a = rec + 0x64 + 16 * layer;
				const uint8_t *b = rec + 0xc4 + 16 * layer;
				IOLog("PLJ110 LAYER: seq=%llu l=%u id=%u src=%d,%d,%dx%d dst=%d,%d,%dx%d\n",
				    plj110_fb_present_seq, layer, id,
				    (int32_t)get32(a, 0), (int32_t)get32(a, 4), (int32_t)get32(a, 8), (int32_t)get32(a, 12),
				    (int32_t)get32(b, 0), (int32_t)get32(b, 4), (int32_t)get32(b, 8), (int32_t)get32(b, 12));
			}
			last_sig = sig;
			same = 0;
		}
	}

	/* Reference: hackios c84b4634277a70beac73921029b1fb6afc2530af,
	 * MiniIOMobileFramebuffer::show (20F66). The 20H392 request also has
	 * surface IDs at +0x54, set bits at +0x104 and cleared bits at +0x108.
	 * PLJ110 has no flip buffer: its default surface aliases dst. Do not erase
	 * that surface before presenting it, or interpret set bits as enable.
	 * Only an explicit removal of layer zero clears the retained picture.
	 * No MT6993 MMIO or page-size-dependent ABI changes here.
	 */
	if (dst != NULL && (!plj110_board() ||
	    ((mask & 1u) && get32(rec, 0x54) == 0))) {
		if(plj110_staged)for(unsigned y=0;y<fHeight;y++)bzero(dst+(uint64_t)y*fRowBytes,fWidth*4);
		else bzero(dst, (size_t)fRowBytes * fHeight);
	}
	/* Logical display smaller than the panel: nothing composes outside it, so
	 * keep the frame around it black (boot logo / console / stale staging). */
	if (plj110_board() && dst != NULL && (fOffX < 0 || fOffY < 0)) {
		const uint32_t left = fOffX < 0 ? (uint32_t)-fOffX : 0, top = fOffY < 0 ? (uint32_t)-fOffY : 0;
		const uint32_t right = left + fLogicalW < fWidth ? left + fLogicalW : fWidth;
		const uint32_t bottom = top + fLogicalH < fHeight ? top + fLogicalH : fHeight;
		for (uint32_t y = 0; y < fHeight; y++) {
			uint8_t *row = dst + (uint64_t)y * fRowBytes;
			if (y < top || y >= bottom) {
				bzero(row, (size_t)fWidth * 4);
				continue;
			}
			if (left) bzero(row, (size_t)left * 4);
			if (right < fWidth) bzero(row + (uint64_t)right * 4, (size_t)(fWidth - right) * 4);
		}
	}
	if (plj110_board()) {
		static unsigned records;
		if (plj110_probe) {
			records++;
			IOLog("PLJ110 SWAP record: id=%u set=%08x clear=%08x surfaces=%u,%u,%u,%u\n",
			    get32(rec, 0x50), mask, get32(rec, 0x108),
			    get32(rec, 0x54), get32(rec, 0x58), get32(rec, 0x5c), get32(rec, 0x60));
		}
	}

	for (uint32_t layer = 0; layer < PLJ110_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		const uint8_t *a = rec + 0x64 + 16 * layer;
		const uint8_t *b = rec + 0xc4 + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if ((!plj110_board() && !(mask & (1u << layer))) || id == 0) {
			continue;
		}
		PLJ110Surface *s = plj110_surface_copy(id);
		if (plj110_fb_swaps_logged < 16) {
			plj110_fb_swaps_logged++;
			IOLog("PLJ110 FB: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || (s == fSurface && s->kernelAddress() == fPixels)) {
			if (plj110_board()) {
				static unsigned skipped;
				if (skipped++ < 24) IOLog("PLJ110 SWAP layer: id=%u layer=%u %s\n", id, layer,
				    s == NULL ? "missing surface" : "default surface retained in place");
			}
			OSSafeReleaseNULL(s);
			continue;
		}
		uintptr_t src = s->kernelAddress();
		plj110_surface_cpu_acquire(s);   /* plj110lc: GPU output becomes CPU-visible */
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		int plj110_format = PLJ110_FMT_BGRA;
		bool plj110_blend = false;
		if (plj110_board()) {
			/* plj110fb_blend=0 is the whole old compositor: raw BGRA copies. */
			plj110_format = plj110_blend_enabled() ? plj110_layer_format(s->pixelFormat) : PLJ110_FMT_BGRA;
			if (plj110_format == PLJ110_FMT_UNSUPPORTED && bpe == 4) {
				static unsigned refused;
				if (refused++ < 16) IOLog("PLJ110 COMPOSE: layer %u surface %u format 0x%x not drawn;no BGRA conversion\n",
				    layer, id, s->pixelFormat);
				s->release();
				continue;
			}
			/* Blend only into a cached target; never read the panel back. */
			plj110_blend = !plj110_first_drawn && plj110_blend_enabled() && dst != (uint8_t *)fPixels;
			/* Scale only when the source rect is plain pixels inside the
			 * surface; anything else keeps the unscaled copy below. */
			int32_t aw = (int32_t)get32(a, 8), ah = (int32_t)get32(a, 12);
			if (bpe == 4 && src != 0 && plj110_blend_enabled() && w > 0 && h > 0 && aw > 0 && ah > 0 &&
			    sx >= 0 && sy >= 0 && (int64_t)sx + aw <= (int64_t)s->width &&
			    (int64_t)sy + ah <= (int64_t)s->height && (aw != w || ah != h) &&
			    s->elementWidth == 1 && s->elementHeight == 1 && s->memory != NULL) {
				uint64_t slast = (uint64_t)s->offset + (uint64_t)(sy + ah - 1) * s->bytesPerRow +
				    (uint64_t)(sx + aw) * 4;
				if (slast <= s->memory->getLength()) {
					int32_t pdx = (dx < 0 || dy < 0) ? 0 : dx, pdy = (dx < 0 || dy < 0) ? 0 : dy;
					plj110_layer_scaled(dst, fRowBytes, fWidth, fHeight, (const uint8_t *)(src + s->offset),
					    s->bytesPerRow, sx, sy, aw, ah, pdx - fOffX, pdy - fOffY, w, h, plj110_format, plj110_blend);
					plj110_first_drawn = false;
					static unsigned scaled;
					if (scaled++ < 8) IOLog("PLJ110 COMPOSE: layer %u surface %u scaled %dx%d -> %dx%d blend=%u\n",
					    layer, id, aw, ah, w, h, plj110_blend ? 1 : 0);
				}
				s->release();
				continue;
			}
		}
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
		if (sx < 0 || sy < 0) {
			sx = sy = 0;
		}
		if (dx < 0 || dy < 0) {
			dx = dy = 0;
		}
		/* Logical (presented) display coordinates -> panel coordinates. */
		dx -= fOffX;
		dy -= fOffY;
		if (dx < 0) {
			sx -= dx;
			w += dx;
			dx = 0;
		}
		if (dy < 0) {
			sy -= dy;
			h += dy;
			dy = 0;
		}
		if (w > (int32_t)s->width - sx) {
			w = (int32_t)s->width - sx;
		}
		if (h > (int32_t)s->height - sy) {
			h = (int32_t)s->height - sy;
		}
		if (w > (int32_t)fWidth - dx) {
			w = (int32_t)fWidth - dx;
		}
		if (h > (int32_t)fHeight - dy) {
			h = (int32_t)fHeight - dy;
		}
		uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
		    (uint64_t)(sx + w) * 4;
		if (w <= 0 || h <= 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->memory == NULL || last > s->memory->getLength()) {
			if (plj110_board_x676c() || (plj110_board() && plj110_probe)) {
				IOLog("PLJ110 FB: copy skipped: w=%d h=%d mem=%p len=%llu last=%llu\n",
				    w, h, s->memory, s->memory ? (unsigned long long)s->memory->getLength() : 0, (unsigned long long)last);
			}
			src = 0;
		}
		if (src != 0 && bpe == 4) {
			if (plj110_probe && sx == 0 && sy == 0 && dx == 0 && dy == 0 && w == (int32_t)fWidth && h == (int32_t)fHeight) {
				struct plj110_fb_sample z = plj110_fb_sample_grid((const uint8_t *)(src + s->offset), fWidth, fHeight, s->bytesPerRow, plj110_diag_logging() ? 64 : 32);
				IOLog("PLJ110 FRAME source seq=%llu id=%u sample=%u nonblack=%u alpha=%u checksum=%08x\n", plj110_fb_present_seq, id, z.samples, z.nonblack, z.opaque, z.checksum);
			}
			if (plj110_board()) {
				for (int32_t y = 0; y < h; y++) {
					plj110_layer_row(dst + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4,
					    (const uint8_t *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
					    (uint32_t)w, plj110_format, plj110_blend);
				}
				plj110_first_drawn = false;
			} else {
				for (int32_t y = 0; y < h; y++) {
					memcpy((void *)(dst + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),
					    (const void *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
					    (size_t)w * 4);
				}
			}

		}
		s->release();
	}
	if (plj110_panel != NULL) {
		memcpy(plj110_panel, dst, (size_t)fRowBytes * fHeight);
		dst = plj110_panel;
		fPLJ110ComposeValid = true;
		static unsigned composed;
		if (composed++ < 4) IOLog("PLJ110 COMPOSE: %u layers blended in shadow, copied to panel\n", plj110_layers);
	} else if (plj110_board()) {
		fPLJ110ComposeValid = false;  /* the panel was written directly or not at all from the shadow */
	}
	if (plj110_board() && dst != NULL) {
		struct plj110_fb_sample z = plj110_fb_sample_grid(dst, fWidth, fHeight, fRowBytes, plj110_diag_logging() ? 64 : 32);
		static int previous_black=-1;
		int black=z.samples && !z.nonblack;
		bool transition=black!=previous_black;
		previous_black=black;
		if (transition) {
			plj110_probe=true;
			IOLog("PLJ110 FRAME black-transition: seq=%llu id=%u black=%d set=%08x clear=%08x surfaces=%u,%u,%u,%u\n",
			 plj110_fb_present_seq,get32(rec,0x50),black,mask,get32(rec,0x108),
			 get32(rec,0x54),get32(rec,0x58),get32(rec,0x5c),get32(rec,0x60));
		}
		if(plj110_probe) {
		IOLog("PLJ110 FRAME destination seq=%llu sample=%u nonblack=%u alpha=%u checksum=%08x mask=%08x\n", plj110_fb_present_seq, z.samples, z.nonblack, z.opaque, z.checksum, mask);
		plj110_fb_probe_count++;
		}
	}
	if(plj110_staged) {
		if(plj110_desktop_frame_queue(dst,plj110_fb_present_seq)) {
			IOLog("PLJ110 DESKTOP FRAME: generation=%llu queued;LK submit deferred;previous image retained\n",plj110_fb_present_seq);
			return;
		}
		for(unsigned y=0;y<fHeight;y++)memcpy((uint8_t *)fPixels+(uint64_t)y*fRowBytes,dst+(uint64_t)y*fRowBytes,fWidth*4);
		dst=(uint8_t *)fPixels;
		IOLog("PLJ110 DESKTOP FRAME: queue rejected before GPU exposure;CPU stage copied to panel\n");
	}
	if (fFlip[0] != NULL) {
		flipBack();
	} else if (plj110_board_x676c()) {
		mtkDsiPush();
	} else if (plj110_board() && dst != NULL && (dst == (uint8_t *)fPixels || (plj110_double && dst == fPLJ110Slot2))) {
		plj110QueuePresent(dst == fPLJ110Slot2 ? 2 : 0);
		if (plj110_probe) IOLog("PLJ110 FRAME submit seq=%llu pending_fresh_TE=%u\n", plj110_fb_present_seq, fPLJ110SubmitPending);
		static unsigned logged;
		if (logged < 4) {
			IOLog("PLJ110 GUI LK submit: fresh TE after completed copy;100us timer,50ms bound,no GPU lock while waiting\n");
			logged++;
		}
	}
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fFB->fLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= PLJ110_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t plj110_fb_logged;        /* selectors already logged (< 64) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;

	switch (selector) {
	case kPLJ110FBGetLayerDefaultSurface:
		out[0] = plj110_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kPLJ110FBSwapBegin:
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kPLJ110FBSwapEnd: {
		uint8_t rec[PLJ110_FB_SWAP_REC_SIZE];
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < PLJ110_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		const uint8_t *input = (const uint8_t *)args->structureInput;
		if (args->structureInputSize == PLJ110_FB_SWAP_REC27_SIZE) {
			input += PLJ110_FB_SWAP_REC27_SHIFT;
		}
		memcpy(rec, input, sizeof(rec));
		fFB->swap(rec);
		break;
	}
	case kPLJ110FBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kPLJ110FBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kPLJ110FBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kPLJ110FBGetDotPitch:
		out[0] = PLJ110_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kPLJ110FBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < PLJ110_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("PLJ110 FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kPLJ110FBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
			if (plj110_board()) {
				plj110_set_display_dark(off);   /* also when stayon keeps the panel lit below */
			}
			/*
			 * topaz: plj110fb_stayon=1 ignores display-off requests (auto-lock)
			 * while there are no buttons or touch to wake the panel again.
			 */
			int stayon = 0;
			if (off && (stayon = plj110_arg("plj110fb_stayon", plj110_board() ? 0 : 1)) != 0) {
				IOLog("PLJ110 FB: display off ignored (plj110fb_stayon)\n");
				break;
			}
			IOLockLock(fFB->fLock);
			bool changed = off != fFB->fPowerOff;
			if (changed) {
				fFB->fPowerOff = off;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;     /* on: redraw the latest frame */
				if (plj110_board()) {
					/* on: fresh cadence, no catch-up burst for time asleep.
					 * off: one callback drains GUI and parks this timer. */
					fFB->plj110PowerTimerArm();
				}
				if (fFB->fPLJ110Bl && fFB->fBlCall != NULL) {
					fFB->fPLJ110BlGen++; /* interrupt an old brightness fade */
					thread_call_enter(fFB->fBlCall); /* DBV0 on off; restore latest level on on */
				}
			}
			uint32_t level = fFB->fBlLevel;
			IOLockUnlock(fFB->fLock);
			if (changed && fFB->fDsi != NULL) {
				if (off) {
					fFB->setPanelOn(false);
				} else {
					fFB->setPanelOn(true);
					fFB->fBlSent = level;
					fFB->setPanelLevel(level);
				}
			}
			IOLog("PLJ110 FB: display %s\n", off ? "off" : "on");
		}
		break;
	case kPLJ110FBSwapWait:
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	if (selector >= 64 || !(plj110_fb_logged & (1ULL << selector))) {
		if (selector < 64) {
			plj110_fb_logged |= 1ULL << selector;
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("PLJ110 FB: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}
#endif /* PLJ110 */
