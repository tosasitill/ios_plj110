# PLJ110 lockup detector

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

Kernel-side diagnostics for system freezes that leave no panic. Boots 445,
451–453, 479 and 483 froze this way: the USB log stopped mid-stream, the device
stayed enumerated on the Mac but answered no requests, and nothing reset it
(`PLJ110Watchdog` accepts check-ins and never fires; the shim's previous-boot
console tail is disabled). This detector reports from interrupt context, so the
report does not depend on the scheduler or on printf's console locks.

Source: `plj110/kernel/src/osfmk/arm64/plj110_lockup.inc` (included by `sleh.c`),
decision functions in `plj110_lockup_policy.h`, USB hooks in
`bsd/dev/plj110_usb_device.c` (mode 3) and `bsd/dev/plj110_usb_log.c` (mode 0).

## Behaviour

Boot-arg `plj110_lockup` (default 3, so no boot-arg space is needed): bit 1
enables detection and reports, bit 2 enables the USB pump. `plj110_lockup=0`
disables everything: no timers and no per-interrupt sampling.

- **Sampling:** every interrupt stores the CPU's time of last interrupt. Every
  timer interrupt also stores the interrupted PC/LR, mode (kernel/user), the
  current thread, whether it was idle, and a frame-pointer walk of up to 12
  frames. The walk stays inside the thread's own kernel stack.
- **Heartbeat:** each CPU keeps its own 500 ms
  `TIMER_CALL_SYS_CRITICAL|TIMER_CALL_LOCAL` timer. A live CPU, including an
  idle one, therefore takes an interrupt at least every period. The timer is
  re-armed if it stops firing.
- **HARD:** a running CPU whose last interrupt is ≥3 s old (interrupts masked,
  or the core wedged, e.g. on a bus access that never completes). Another CPU
  reports it, using its last interrupt sample, then sends it a no-op IPI.
- **SOFT:** one non-idle thread was seen in kernel mode at every timer sample
  for ≥4 s, with no dispatch on that CPU. The CPU reports this about itself.
- **USB:** the USB log worker has not run its loop for ≥3 s. The report
  includes the worker's saved kernel stack, showing where it is blocked. With
  bit 2 set, the detector then serves EP0 for up to 40 ms per half period from
  interrupt context. It answers only descriptors, GET_STATUS/GET_CONFIGURATION
  and log-frame requests; everything else stalls. It never touches mutexes,
  DMA or data endpoints, so the host logger can keep pulling the report. A bus
  reset only rearms EP0, so the host cannot re-enumerate during a freeze.
- **Output:** formatted locally and appended to the lock-free log ring
  (`plj110_log_append`), which also mirrors into pstore. One CPU reports at a
  time. A condition is reported at once, then every 10 s while it persists,
  each time with a per-CPU table.

Cost: 16 extra timer wakeups per second (8 CPUs × 2), one timestamp per
interrupt, and a ≤12-frame walk per timer interrupt. The tree's existing
`plj110_kprof_sample` already does a comparable walk.

## Log lines

```
PLJ110 LOCKUP: armed mode=3 period=500ms ... slide=0x... stext=0x... cpus=8
PLJ110 LOCKUP: HARD cpuN no interrupt for Mms (reporter cpuR); ipi since ping=n/a|acked|none
PLJ110 LOCKUP: SOFT cpuN one thread in kernel for Mms without a dispatch
PLJ110 LOCKUP: USB log worker idle for Mms; pump=on pumps=K; worker thread=... wait=0x...
PLJ110 LOCKUP {hard|soft|table} cpuN: running=… irq_age=… dispatch_age=… sample_age=… mode=… pc=… lr=… active thread=… pid=… proc=… tname=… state=… wait=…
PLJ110 LOCKUP {sample-stack|usb-worker-saved} cpuN frames=K: <return addresses>
PLJ110 LOCKUP live cpuN: kthread=0|1 continuation=<pc> stack=<base> pri=<n>
PLJ110 LOCKUP live-stack cpuN <offset>><next offset>:<return address> ...   (first HARD only; offsets from the stack top, may include stale frames)
```

Addresses are slid kernel addresses. Subtract `slide` from the banner and
look them up in the matching unslid kernel
(`plj110/out/<name>-kernel/`, or the prelinked kernel of the same candidate).

## Reading a freeze

1. `armed` must appear once, shortly after boot. If it is absent, the
   detector never ran on this kernel.
2. If HARD names a CPU, its last sample shows where it was before it stopped
   taking interrupts. `sample_age` tells how fresh that sample is. Its
   `active` thread is the thread that never yielded.
3. If USB shows worker idle with no HARD/SOFT, CPUs are alive but threads
   stopped making progress (a deadlock or a priority problem). The worker's
   saved stack and `wait=` name what it is blocked on.
4. No lines after the freeze means either every CPU stopped taking interrupts
   (one hung core can still stop the others if they wait on it with
   interrupts masked), or the USB pump could not reach the host.

## Tests

`SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" python3 -I plj110/lockup/test_lockup_policy.py`
covers the decision header: hard staleness, soft streaks, USB stall, report
pacing and the frame-walk bounds. The interrupt paths and the EP0 pump are
verified only on the device.
