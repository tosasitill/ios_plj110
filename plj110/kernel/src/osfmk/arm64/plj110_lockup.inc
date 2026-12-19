/* SPDX-License-Identifier: MIT */
/*
 * PLJ110 lockup detector. Included by sleh.c (PLJ110 only); contract and log
 * format in plj110/lockup/README.md, decisions in plj110_lockup_policy.h.
 *
 * Boots 445/451-453/479/483 froze with no panic: the USB log stopped
 * mid-stream, the device kept its USB identity but answered nothing, and the
 * platform watchdog service never fires. This records where every CPU was
 * when it last took an interrupt and reports from interrupt context, so it
 * needs neither the scheduler nor printf's console locks:
 *
 * - each CPU takes its own 500 ms TIMER_CALL_LOCAL heartbeat timer, so a live
 *   CPU's last-interrupt age stays near the period even when idle;
 * - hard: another CPU's last interrupt is older than 3 s (interrupts masked
 *   or the core wedged): report its last interrupted PC/LR/stack and thread,
 *   then send it a no-op IPI;
 * - soft: the same non-idle thread was sampled in kernel mode at every timer
 *   interrupt for 4 s with no dispatch on that CPU: the CPU reports itself;
 * - USB: the log worker has not looped for 3 s: report its blocked kernel
 *   stack, then (mode bit 2) serve EP0 log requests from this interrupt so
 *   the host can still collect the report.
 *
 * Output is formatted locally and appended to the lock-free log ring
 * (plj110_log_append, which also mirrors to pstore). One CPU reports at a
 * time; a condition reports at once and then every 10 s while it persists.
 * Boot-arg plj110_lockup (default 3): bit 1 detect/report, bit 2 USB pump;
 * 0 disables everything (no timers, no per-IRQ sampling).
 */
#include <stdarg.h>
#include <arm/cpu_internal.h>
#include <kern/processor.h>
#include <kern/thread_kernel_state.h>
#include <kern/timer_call.h>
#include "plj110_lockup_policy.h"

extern void plj110_log_append(const char *, int);
extern int vsnprintf(char *, size_t, const char *, va_list);
extern int plj110_arg(const char *, int);
struct proc;
extern char *proc_best_name(struct proc *);
extern int proc_pid(struct proc *);

#define PLJ110LK_DEPTH 12
#define PLJ110LK_NAME 64

struct plj110lk_cpu {
	volatile uint64_t last_irq;     /* any interrupt taken on this CPU */
	volatile uint64_t timers, ipis; /* counts */
	/* Interrupted context at this CPU's most recent timer interrupt. */
	uint64_t at, pc, lr;
	uint64_t stack[PLJ110LK_DEPTH];
	uint32_t depth;
	uintptr_t thread;
	bool kernel, idle, armed;
	struct plj110lk_streak streak;
	/* Detector bookkeeping. */
	uint64_t last_fire, fires, hard_last, soft_last, ping_ipis;
	struct timer_call call;
};

static struct plj110lk_cpu plj110lk_cpus[MAX_CPUS];
static volatile int plj110lk_mode = -1; /* -1: boot-arg not read yet */
static uint64_t plj110lk_period, plj110lk_hard_limit, plj110lk_soft_limit, plj110lk_usb_limit,
    plj110lk_repeat, plj110lk_pump_budget;
static uint32_t plj110lk_busy;
static bool plj110lk_banner;
static volatile uint64_t *volatile plj110lk_usb_beat;
static void (*volatile plj110lk_usb_pump)(uint64_t);
static thread_t volatile plj110lk_usb_thread;
static uint64_t plj110lk_usb_last, plj110lk_pumps, plj110lk_pump_at;

static uint64_t
plj110lk_ms(uint64_t abs)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_MSEC;
}

static void
plj110lk_line(const char *fmt, ...)
{
	char buf[320];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(buf) - 2) {
		n = (int)sizeof(buf) - 2;
	}
	buf[n++] = '\n';
	plj110_log_append(buf, n);
}

static void
plj110lk_init(void)
{
	int mode = plj110_early_is() ? plj110_arg("plj110_lockup", 3) : 0;
	if (mode < 0) {
		mode = 0;
	}
	nanoseconds_to_absolutetime(500 * NSEC_PER_MSEC, &plj110lk_period);
	nanoseconds_to_absolutetime(3000 * NSEC_PER_MSEC, &plj110lk_hard_limit);
	nanoseconds_to_absolutetime(4000 * NSEC_PER_MSEC, &plj110lk_soft_limit);
	nanoseconds_to_absolutetime(3000 * NSEC_PER_MSEC, &plj110lk_usb_limit);
	nanoseconds_to_absolutetime(10000 * NSEC_PER_MSEC, &plj110lk_repeat);
	nanoseconds_to_absolutetime(40 * NSEC_PER_MSEC, &plj110lk_pump_budget);
	__atomic_store_n(&plj110lk_mode, mode, __ATOMIC_RELEASE);
}

/* Every interrupt on this CPU. kind: 1 timer, 2 IPI, 0 other. */
static void
plj110_lockup_irq(arm_saved_state_t *state, int kind)
{
	if (__atomic_load_n(&plj110lk_mode, __ATOMIC_ACQUIRE) <= 0) {
		return;
	}
	struct plj110lk_cpu *c = &plj110lk_cpus[cpu_number()];
	uint64_t now = mach_absolute_time();
	c->last_irq = now;
	if (kind == 2) {
		c->ipis++;
	}
	if (kind != 1) {
		return;
	}
	c->timers++;
	thread_t th = current_thread();
	processor_t p = current_processor();
	c->at = now;
	c->thread = (uintptr_t)th;
	c->idle = th == p->idle_thread;
	c->kernel = PSR64_IS_KERNEL(get_saved_state_cpsr(state));
	c->pc = get_saved_state_pc(state);
	c->lr = get_saved_state_lr(state);
	uint32_t d = 0;
	if (c->kernel && !c->idle && th->kernel_stack) {
		uint64_t lo = th->kernel_stack, hi = lo + kernel_stack_size;
		uint64_t fp = get_saved_state_fp(state), prev = 0;
		while (d < PLJ110LK_DEPTH && plj110lk_frame_ok(fp, prev, lo, hi)) {
			const uint64_t *f = (const uint64_t *)fp;
			c->stack[d++] = f[1];
			prev = fp;
			fp = f[0];
		}
	}
	c->depth = d;
	(void)plj110lk_streak_update(&c->streak, now, c->thread, c->kernel, c->idle, p->last_dispatch);
}

static void
plj110lk_thread_desc(thread_t th, char *out, size_t size)
{
	if (th == THREAD_NULL) {
		snprintf(out, size, "thread=0");
		return;
	}
	char name[PLJ110LK_NAME];
	name[0] = '\0';
	thread_get_thread_name(th, name);
	name[PLJ110LK_NAME - 1] = '\0'; /* bcopy of a fixed-size name, not a C string copy */
	struct proc *p = get_bsdthreadtask_info(th);
	snprintf(out, size, "thread=%p tid=%llu pid=%d proc=%s tname=%s state=0x%x wait=0x%llx",
	    th, thread_tid(th), p ? proc_pid(p) : -1, p ? proc_best_name(p) : "?",
	    name[0] ? name : "-", th->state, (unsigned long long)th->wait_event);
}

static void
plj110lk_stack_line(const char *what, int cpu, const uint64_t *s, uint32_t depth)
{
	char buf[256];
	int n = snprintf(buf, sizeof(buf), "PLJ110 LOCKUP %s cpu%d frames=%u:", what, cpu, depth);
	for (uint32_t i = 0; i < depth && n > 0 && n < (int)sizeof(buf) - 20; i++) {
		n += snprintf(buf + n, sizeof(buf) - (size_t)n, " %llx", s[i]);
	}
	plj110lk_line("%s", buf);
}

/* Saved kernel context of a thread that is not running (blocked/runnable). */
static uint32_t
plj110lk_blocked_stack(thread_t th, uint64_t *out, uint32_t max)
{
	if (th == THREAD_NULL || !th->kernel_stack || max == 0) {
		return 0;
	}
	const struct arm_kernel_saved_state *ss = &thread_get_kernel_state(th)->machine.ss;
	uint64_t lo = th->kernel_stack, hi = lo + kernel_stack_size;
	uint64_t fp = ss->fp, prev = 0;
	uint32_t d = 0;
	out[d++] = ss->lr;
	while (d < max && plj110lk_frame_ok(fp, prev, lo, hi)) {
		const uint64_t *f = (const uint64_t *)fp;
		out[d++] = f[1];
		prev = fp;
		fp = f[0];
	}
	return d;
}

static void
plj110lk_cpu_report(int k, uint64_t now, const char *tag)
{
	struct plj110lk_cpu *c = &plj110lk_cpus[k];
	cpu_data_t *cd = cpu_datap(k);
	processor_t p = cpu_to_processor(k);
	char desc[200];
	plj110lk_thread_desc(p ? p->active_thread : THREAD_NULL, desc, sizeof(desc));
	plj110lk_line("PLJ110 LOCKUP %s cpu%d: running=%d irq_age=%llums timers=%llu ipis=%llu dispatch_age=%llums "
	    "sample_age=%llums mode=%s idle=%d pc=%llx lr=%llx signal=0x%x active %s",
	    tag, k, cd ? cd->cpu_running : -1, c->last_irq ? plj110lk_ms(now - c->last_irq) : 0,
	    c->timers, c->ipis, p && p->last_dispatch && now > p->last_dispatch ? plj110lk_ms(now - p->last_dispatch) : 0,
	    c->at ? plj110lk_ms(now - c->at) : 0, c->kernel ? "kernel" : "user", c->idle,
	    c->pc, c->lr, cd ? cd->cpu_signal : 0, desc);
	if (c->depth) {
		plj110lk_stack_line("sample-stack", k, c->stack, c->depth);
	}
}

/*
 * The last sample shows what a wedged CPU was interrupted in, not the thread
 * it was running when it stopped. Its registers are out of reach, but its
 * kernel stack is coherent memory: list every frame record (fp link into the
 * same stack, lr in the kernel collection) as "offset from the stack top:lr".
 * Records below the live sp are stale; follow the links from the top offline.
 * Only for a hard-stale CPU, whose active thread cannot leave its stack.
 */
static void
plj110lk_live_stack(int k)
{
	processor_t p = cpu_to_processor(k);
	thread_t th = p ? p->active_thread : THREAD_NULL;
	if (th == THREAD_NULL || !th->kernel_stack) {
		return;
	}
	uint64_t lo = th->kernel_stack, hi = lo + kernel_stack_size;
	plj110lk_line("PLJ110 LOCKUP live cpu%d: kthread=%d continuation=%lx stack=%llx pri=%d", k,
	    get_threadtask(th) == kernel_task, (unsigned long)th->continuation, lo, th->sched_pri);
	char buf[256];
	int n = 0;
	uint32_t found = 0;
	for (uint64_t a = hi - 16; a >= lo && found < 48; a -= 16) {
		const volatile uint64_t *f = (const volatile uint64_t *)a;
		uint64_t fp = f[0], lr = f[1];
		if ((fp != 0 && (fp <= a || fp > hi - 16 || (fp & 15))) || ((lr >> 32) & 0x3f) != 0x30 || (lr & 3)) {
			continue;
		}
		n += snprintf(buf + n, sizeof(buf) - (size_t)n, " %llx>%llx:%llx", hi - a,
		    fp ? hi - fp : 0, lr);
		if (++found % 6 == 0) {
			plj110lk_line("PLJ110 LOCKUP live-stack cpu%d%s", k, buf);
			n = 0;
		}
	}
	if (n) {
		plj110lk_line("PLJ110 LOCKUP live-stack cpu%d%s", k, buf);
	}
}

static void
plj110lk_check(int self, uint64_t now)
{
	if (__atomic_exchange_n(&plj110lk_busy, 1, __ATOMIC_ACQUIRE)) {
		return;
	}
	int mode = plj110lk_mode;
	if (!plj110lk_banner) {
		plj110lk_banner = true;
		plj110lk_line("PLJ110 LOCKUP: armed mode=%d period=500ms hard=3000ms soft=4000ms usb=3000ms repeat=10s "
		    "pump=%s slide=0x%lx stext=0x%lx cpus=%d",
		    mode, (mode & PLJ110LK_MODE_PUMP) ? "on" : "off", (unsigned long)vm_kernel_slide,
		    (unsigned long)vm_kernel_stext, ml_get_max_cpu_number() + 1);
	}
	bool any = false;
	int max = ml_get_max_cpu_number();

	/* Soft: this CPU, from the samples its own timer interrupts took. */
	struct plj110lk_cpu *me = &plj110lk_cpus[self];
	uint64_t run = me->streak.thread && now > me->streak.since ? now - me->streak.since : 0;
	if (plj110lk_report_due(&me->soft_last, run >= plj110lk_soft_limit, now, plj110lk_repeat)) {
		plj110lk_line("PLJ110 LOCKUP: SOFT cpu%d one thread in kernel for %llums without a dispatch",
		    self, plj110lk_ms(run));
		plj110lk_cpu_report(self, now, "soft");
		any = true;
	}

	/* Hard: every other running CPU must have taken an interrupt recently. */
	for (int k = 0; k <= max && k < MAX_CPUS; k++) {
		cpu_data_t *cd = k == self ? NULL : cpu_datap(k);
		if (cd == NULL) {
			continue;
		}
		struct plj110lk_cpu *o = &plj110lk_cpus[k];
		uint64_t last = o->last_irq;
		bool stale = plj110lk_hard_stale(now, cd->cpu_running, last, plj110lk_hard_limit);
		bool first = stale && o->hard_last == 0;
		if (plj110lk_report_due(&o->hard_last, stale, now, plj110lk_repeat)) {
			plj110lk_line("PLJ110 LOCKUP: HARD cpu%d no interrupt for %llums (reporter cpu%d); ipi since ping=%s",
			    k, plj110lk_ms(now - last), self,
			    first ? "n/a" : (o->ipis != o->ping_ipis ? "acked" : "none"));
			plj110lk_cpu_report(k, now, "hard");
			if (first) {
				plj110lk_live_stack(k);
			}
			o->ping_ipis = o->ipis;
			(void)cpu_signal(cd, SIGPnop, NULL, NULL);
			any = true;
		}
	}

	/* USB log worker: the only path the report has off the device. */
	volatile uint64_t *beatp = plj110lk_usb_beat;
	uint64_t beat = beatp ? *beatp : 0;
	bool usb = plj110lk_usb_stalled(now, beat, plj110lk_usb_limit);
	if (plj110lk_report_due(&plj110lk_usb_last, usb, now, plj110lk_repeat)) {
		thread_t w = plj110lk_usb_thread;
		char desc[200];
		plj110lk_thread_desc(w, desc, sizeof(desc));
		plj110lk_line("PLJ110 LOCKUP: USB log worker idle for %llums; pump=%s pumps=%llu; worker %s",
		    plj110lk_ms(now - beat), (mode & PLJ110LK_MODE_PUMP) ? "on" : "off", plj110lk_pumps, desc);
		uint64_t s[PLJ110LK_DEPTH];
		uint32_t d = plj110lk_blocked_stack(w, s, PLJ110LK_DEPTH);
		if (d) {
			plj110lk_stack_line("usb-worker-saved", -1, s, d);
		}
		any = true;
	}

	if (any) {
		for (int k = 0; k <= max && k < MAX_CPUS; k++) {
			if (cpu_datap(k) != NULL) {
				plj110lk_cpu_report(k, now, "table");
			}
		}
	}
	void (*pump)(uint64_t) = plj110lk_usb_pump;
	/* Every CPU's heartbeat runs this check; pump from one of them per half
	 * period so a stalled worker costs ~8% of one CPU, not of all eight. */
	if (usb && (mode & PLJ110LK_MODE_PUMP) && pump && now - plj110lk_pump_at >= plj110lk_period / 2) {
		plj110lk_pump_at = now;
		plj110lk_pumps++;
		pump(mach_absolute_time() + plj110lk_pump_budget);
	}
	__atomic_store_n(&plj110lk_busy, 0, __ATOMIC_RELEASE);
}

static void
plj110lk_fire(__unused timer_call_param_t p0, __unused timer_call_param_t p1)
{
	int cpu = cpu_number();
	struct plj110lk_cpu *c = &plj110lk_cpus[cpu];
	uint64_t now = mach_absolute_time();
	c->last_fire = now;
	c->fires++;
	timer_call_enter(&c->call, now + plj110lk_period, TIMER_CALL_SYS_CRITICAL | TIMER_CALL_LOCAL);
	plj110lk_check(cpu, now);
}

/* After rtclock_intr on this CPU: read the boot-arg once, then keep this
 * CPU's own heartbeat timer armed (re-armed if it stopped firing, e.g. after
 * the CPU was offline). Each CPU only ever touches its own timer_call. */
static void
plj110_lockup_timer_tail(void)
{
	int mode = __atomic_load_n(&plj110lk_mode, __ATOMIC_ACQUIRE);
	if (mode < 0) {
		plj110lk_init();
		mode = __atomic_load_n(&plj110lk_mode, __ATOMIC_ACQUIRE);
	}
	if (mode <= 0) {
		return;
	}
	struct plj110lk_cpu *c = &plj110lk_cpus[cpu_number()];
	uint64_t now = mach_absolute_time();
	if (!c->armed) {
		timer_call_setup(&c->call, plj110lk_fire, NULL);
		c->armed = true;
	} else if (c->last_fire && now - c->last_fire < 4 * plj110lk_period) {
		return;
	}
	c->last_fire = now;
	timer_call_enter(&c->call, now + plj110lk_period, TIMER_CALL_SYS_CRITICAL | TIMER_CALL_LOCAL);
}

/* Called once by the USB log worker before its loop. */
void plj110_lockup_usb_attach(volatile uint64_t *beat, void (*pump)(uint64_t));
void
plj110_lockup_usb_attach(volatile uint64_t *beat, void (*pump)(uint64_t))
{
	plj110lk_usb_thread = current_thread();
	plj110lk_usb_pump = pump;
	__atomic_store_n(&plj110lk_usb_beat, beat, __ATOMIC_RELEASE);
}
