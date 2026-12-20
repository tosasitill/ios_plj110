/* MT6993 / MT6661 SID4 buttons. Captured DT mt6661keys power/home/home2
 * maps to Linux 116/115/114. Stock mtk-spmi-pmic.c acknowledges W1C
 * PSC_TOP_INT_STATUS0; core.h IRQ64..69 are three presses then releases.
 * PMIF-M SWINF2, serialized with RTC/modem/camera through PLJ110PMIF.
 * Never touch the touch driver's PMIF-P.
 * No long-press reset, regulator, pinmux or global interrupt writes. */
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/reboot.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOPlatformExpert.h>
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern int plj110_early_is(void);
extern int plj110_arg(const char *name, int def);
extern int reboot_kernel(int, char *);
extern int PLJ110PMIFAcquire(void);
extern void PLJ110PMIFRelease(void);
extern void plj110_hid_key(int, int);
extern kern_return_t thread_terminate(thread_t);
static vm_offset_t key_pmif;
static unsigned key_down;

#define PLJ110_BOOTLOADER_MAGIC 3u
#define PLJ110_WATCHDOG_REBOOT_MODE_OFF 0x24u
#define PLJ110_WATCHDOG_SWRST_OFF 0x14u
#define PLJ110_WATCHDOG_MODE_KEY 0x22000000u
#define PLJ110_WATCHDOG_MODE_IRQ_EN (1u << 3)
#define PLJ110_WATCHDOG_SWRST_KEY 0x1209u
static vm_offset_t reboot_mode_mmio;
static int reboot_bootloader_armed;
static int (*prior_halt_restart)(unsigned int);

static uint32_t reboot_mode_read(void)
{
 return *(volatile uint32_t *)(reboot_mode_mmio + PLJ110_WATCHDOG_REBOOT_MODE_OFF);
}

static void reboot_mode_write(uint32_t value)
{
 *(volatile uint32_t *)(reboot_mode_mmio + PLJ110_WATCHDOG_REBOOT_MODE_OFF) = value;
 __asm__ volatile("dsb sy" ::: "memory");
}

static void reboot_watchdog_reset(void)
{
 uint32_t mode=*(volatile uint32_t *)reboot_mode_mmio;
 *(volatile uint32_t *)reboot_mode_mmio=(mode & ~PLJ110_WATCHDOG_MODE_IRQ_EN) |
     PLJ110_WATCHDOG_MODE_KEY;
 __asm__ volatile("dsb sy" ::: "memory");
 for (;;) {
  *(volatile uint32_t *)(reboot_mode_mmio + PLJ110_WATCHDOG_SWRST_OFF)=PLJ110_WATCHDOG_SWRST_KEY;
  __asm__ volatile("dsb sy" ::: "memory");
  delay(5);
 }
}

/* OPPO MT6993 Android (mt6993.dts reboot-mode on toprgu 0x24, mask 0xf;
 * aee/hangdet.c WDT_NONRST_REG2=0x24: stage bits 29-31, KERNEL=3, reboot
 * flag bit 11 cleared by the restart notifier before every orderly reset).
 * Android then resets through PSCI SYSTEM_RESET (priority 129 > mtk_wdt 128);
 * a TOPRGU SWRST is the abnormal-reset path LK classifies via these bits. */
static uint32_t reboot_mode_value(uint32_t before)
{
 return (before & ~(0xfu | (1u << 11) | (7u << 29))) |
     PLJ110_BOOTLOADER_MAGIC | (3u << 29);
}

#define PLJ110_WATCHDOG_NONRST1_OFF 0x20u
/* LK sometimes ignores a correctly written reboot-mode magic and boots
 * iOS again: in 20 logged rounds every re-entry (9/9) had run camera
 * sensor calibration before return-fb, and every no-calibration round
 * (11/11) reached fastboot. The only TOPRGU state coupled to camera
 * activity is NONRST_REG1 (+0x20), which the camera/haptic breadcrumb
 * (plj110_haptic.c) leaves at 0xC5......; Android hangdet uses only
 * REG2 (+0x24), so REG1 may be how LK classifies the reset as abnormal
 * and skips the reboot-mode check. Clear it before writing the magic
 * and log the full TOPRGU window so the next failure is attributable
 * from the USB log alone. plj110_fbtest=1 keeps the old behaviour for
 * a same-image A/B; delete the switch once causality is proven. */
static void reboot_clear_nonrst1(void)
{
 uint32_t nonrst1 = *(volatile uint32_t *)(reboot_mode_mmio +
     PLJ110_WATCHDOG_NONRST1_OFF);
 int keep = plj110_arg("plj110_fbtest", 0) == 1;
 if (!keep) {
  *(volatile uint32_t *)(reboot_mode_mmio +
      PLJ110_WATCHDOG_NONRST1_OFF) = 0;
  __asm__ volatile("dsb sy" ::: "memory");
 }
 printf("PLJ110 BOOTLOADER: TOPRGU +0x00=%08x +0x0c=%08x +0x20=%08x%s +0x24=%08x\n",
     *(volatile uint32_t *)reboot_mode_mmio,
     *(volatile uint32_t *)(reboot_mode_mmio + 0x0c),
     nonrst1, keep ? " (kept, plj110_fbtest=1)" : "->0",
     reboot_mode_read());
}

static int reboot_halt_restart(unsigned int type)
{
 if (type == kPERestartCPU && __atomic_load_n(&reboot_bootloader_armed,
     __ATOMIC_ACQUIRE)) {
  reboot_clear_nonrst1();
  uint32_t before = reboot_mode_read();
  uint32_t wanted = reboot_mode_value(before);
  reboot_mode_write(wanted);
  uint32_t actual = reboot_mode_read();
  printf("PLJ110 BOOTLOADER: 1c010024 %08x -> %08x (read %08x); PSCI SYSTEM_RESET\n",
      before, wanted, actual);
  __asm__ volatile("dsb sy" ::: "memory");
  {
   register uint64_t x0 __asm__("x0") = 0x84000009u;
   __asm__ volatile("smc #0" : "+r"(x0) ::
       "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
       "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
  }
  printf("PLJ110 BOOTLOADER: PSCI SYSTEM_RESET returned; watchdog fallback\n");
  reboot_watchdog_reset();
 }
 return prior_halt_restart ? prior_halt_restart(type) : -1;
}

static void reboot_install_hook(void)
{
 if (PE_halt_restart != reboot_halt_restart) {
  prior_halt_restart = PE_halt_restart;
  PE_halt_restart = reboot_halt_restart;
 }
}

static void reboot_request_worker(__unused void *arg, __unused wait_result_t result)
{
 /* Let the USB status stage finish before normal shutdown tears down EP0. */
 delay(100);
 int error=reboot_kernel(RB_AUTOBOOT,NULL);
 __atomic_store_n(&reboot_bootloader_armed,0,__ATOMIC_RELEASE);
 printf("PLJ110 BOOTLOADER: shutdown request returned %d\n",error);
 (void)thread_terminate(current_thread());
}

int plj110_reboot_bootloader_request(void)
{
 if (!plj110_early_is() || !reboot_mode_mmio) {
  return ENXIO;
 }
 reboot_install_hook();
 if (__atomic_exchange_n(&reboot_bootloader_armed,1,__ATOMIC_ACQ_REL)) {
  return EBUSY;
 }
 {
  uint32_t now=reboot_mode_read();
  printf("PLJ110 BOOTLOADER: armed; 1c010024=%08x (mode=%u flag11=%u stage=%u) will write %08x; syncing and shutting down\n",
      now, now & 0xfu, (now >> 11) & 1u, now >> 29, reboot_mode_value(now));
 }
 thread_t t;
 if(kernel_thread_start(reboot_request_worker,NULL,&t)!=KERN_SUCCESS) {
  __atomic_store_n(&reboot_bootloader_armed,0,__ATOMIC_RELEASE);
  return ENOMEM;
 }
 thread_deallocate(t);
 return 0;
}

static int sysctl_plj110_reboot_bootloader(__unused struct sysctl_oid *oidp,
    __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
 int value = 0;
 int error = sysctl_handle_int(oidp, &value, 0, req);
 if (error || !req->newptr) {
  return error;
 }
 if (value != 1) {
  return EINVAL;
 }
 return plj110_reboot_bootloader_request();
}
SYSCTL_PROC(_debug, OID_AUTO, plj110_reboot_bootloader,
    CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, 0, 0,
    sysctl_plj110_reboot_bootloader, "I", "PLJ110 PLJ110: reboot to MT6993 fastboot");
static uint32_t kr(unsigned off) { return *(volatile uint32_t *)(key_pmif+off); }
static void kw(unsigned off,uint32_t v) {
 *(volatile uint32_t *)(key_pmif+off)=v;
 __asm__ volatile("dsb sy" ::: "memory");
}
static int wait_state(unsigned state) {
 for(unsigned n=0;n<1000;n++) {
  uint32_t v=kr(0x8a8);
  if(v&(1u<<18))return -1;
  if(((v>>1)&7)==state)return 0;
  delay(1);
 }
 return -1;
}
static int key_read(unsigned reg,uint8_t *value) {
 if(reg!=8&&reg!=0x23&&reg!=0x90f&&reg!=0x91b)return -1;
 if(PLJ110PMIFAcquire())return -1;
 int e=wait_state(0);
 if(!e) {
  kw(0x880,(3u<<30)|(4u<<24)|reg);e=wait_state(6);
  if(!e){*value=(uint8_t)kr(0x894);kw(0x8a4,1);e=wait_state(0);}
 }
 PLJ110PMIFRelease();return e;
}
static int key_write(unsigned reg,uint8_t value) {
 /* Only enable register RMW and the six W1C event bits. */
 if(reg!=0x90f&&reg!=0x91b)return -1;
 if(reg==0x91b&&(value&~0x3f))return -1;
 if(PLJ110PMIFAcquire())return -1;
 int e=wait_state(0);
 if(!e){kw(0x884,value);kw(0x880,(3u<<30)|(1u<<29)|(4u<<24)|reg);e=wait_state(0);}
 PLJ110PMIFRelease();return e;
}
static void emit(unsigned key,int down) {
 unsigned bit=1u<<key;
 if(!!(key_down&bit)==!!down)return;
 if(down)key_down|=bit;else key_down&=~bit;
 plj110_hid_key((int)key,down);
 printf("PLJ110 KEYS: key=%u %s HID dispatched\n",key,down?"down":"up");
}
/* OPPO Snap Key (left side, oplus_magic_key in captured DT): GPIO14 on
 * pinctrl 0x1002d000, pin14 mode0, active-low, debounce 32ms, wakeup.
 * Mapped to iOS Action Button (key 4); driver emits raw down/up only,
 * long-press semantics belong to SpringBoard. Default on, plj110_action_key=0 off. */
static vm_offset_t action_gpio;
static int action_state=-1,action_candidate=-1,action_stable;
static uint32_t agr(unsigned off){return *(volatile uint32_t *)(action_gpio+off);}
static void action_init(void){
 if(plj110_arg("plj110_action_key",1)!=1)return;
 action_gpio=ml_io_map(0x1002d000,0x1000);
 if(!action_gpio){printf("PLJ110 ACTION: gpio map failed; disabled\n");return;}
 unsigned mode=(agr(0x330)>>16)&31;
 if(mode!=0){printf("PLJ110 ACTION: GPIO14 mode=%u !=0 fail-closed; disabled\n",mode);action_gpio=0;return;}
 /* DIR bank 0x000 clear bit14 via CLR offset +8: input. */
 *(volatile uint32_t *)(action_gpio+8)=1u<<14;
 __asm__ volatile("dsb sy" ::: "memory");
 action_state=action_candidate=((agr(0x200)>>14)&1)?0:1;
 printf("PLJ110 ACTION: GPIO14 mode0 input din=%u initial %s; polling with keys 8ms debounce 32ms\n",
     (agr(0x200)>>14)&1,action_state?"down":"up");
}
static void action_poll(void){
 if(!action_gpio)return;
 int down=((agr(0x200)>>14)&1)?0:1;
 if(down!=action_candidate){action_candidate=down;action_stable=1;return;}
 if(++action_stable<4||down==action_state)return;
 action_state=down;
 printf("PLJ110 ACTION: GPIO14 %s\n",down?"down":"up");
 emit(4,down);
}
static void run(void) {
 uint8_t id=0,en=0,events=0,raw=0;
 action_init();
 key_pmif=ml_io_map(0x1c01a000,0x1000);
 if(!key_pmif)return;
 printf("PLJ110 KEYS: PMIF-M init=%08x sta=%08x SID4\n",kr(0),kr(0x8a8));
 if(!(kr(0)&1)||key_read(8,&id)|| (id!=0x10&&id!=0x20)) {
  printf("PLJ110 KEYS: unavailable HWCID=%02x; stopped\n",id);return;
 }
 if(key_read(0x90f,&en)||key_read(0x91b,&events)||key_read(0x23,&raw))return;
 printf("PLJ110 KEYS: HWCID=%02x enable=%02x pending=%02x topstatus=%02x\n",id,en,events,raw);
 /* Discard events predating ownership, including the boot key. */
 if(key_write(0x91b,events&0x3f)||key_write(0x90f,en|0x3f)||key_read(0x90f,&en)||(en&0x3f)!=0x3f) {
  printf("PLJ110 KEYS: enable/ack failed; stopped\n");return;
 }
 printf("PLJ110 KEYS: ready power/volume-up/volume-down, latched IRQ polling 8ms\n");
 for(;;) {
  action_poll();
  /* Key latency triage: the poll shares PLJ110PMIF with gauge/RTC/modem/camera; report any read
   * that waited longer than 20 ms so a late HID event can be attributed. */
  uint64_t t0=mach_absolute_time();
  if(key_read(0x91b,&events))break;
  {
   uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time()-t0,&ns);
   if(ns>20*NSEC_PER_MSEC)printf("PLJ110 KEYS: PMIF poll stalled %llu ms\n",ns/NSEC_PER_MSEC);
  }
  events&=0x3f;
  if(events) {
   /* Acknowledge captured edges before dispatch, do not clear unrelated bits. */
   if(key_write(0x91b,events))break;
   printf("PLJ110 KEYS: edges=%02x previous=%x\n",events,key_down);
   for(unsigned k=0;k<3;k++) {
    unsigned press=events&(1u<<k),release=events&(1u<<(k+3));
    if(press&&release) {
     /* Latches contain no ordering. Do not invent a long hold: report a
      * complete short tap from released state, or release a held key. */
     printf("PLJ110 KEYS: coalesced edges key=%u; ordering unavailable\n",k);
     if(!(key_down&(1u<<k)))emit(k,1);
     emit(k,0);
    }else if(press)emit(k,1);else if(release)emit(k,0);
   }
  }
  uint64_t deadline;clock_interval_to_deadline(8,NSEC_PER_MSEC,&deadline);
  (void)assert_wait_deadline(&key_down,THREAD_UNINT,deadline);
  thread_block(THREAD_CONTINUE_NULL);
 }
 for(unsigned k=0;k<3;k++)emit(k,0);
 emit(4,0);
 printf("PLJ110 KEYS: transport failed sta=%08x; all held keys released, stopped\n",kr(0x8a8));
}
static void worker(void *arg,wait_result_t result) {
 (void)arg;(void)result;run();(void)thread_terminate(current_thread());
}
void plj110_keys_init(void) {
 static int started;
 if(!plj110_early_is()||started)return;
 started=1;
 if(!reboot_mode_mmio)reboot_mode_mmio=ml_io_map(0x1c010000,0x1000);
 if(reboot_mode_mmio) {
  reboot_install_hook();
  printf("PLJ110 BOOTLOADER: watchdog mode mapped at %lx; root sysctl debug.plj110_reboot_bootloader ready\n",
      (unsigned long)reboot_mode_mmio);
 } else printf("PLJ110 BOOTLOADER: watchdog mapping failed; sysctl unavailable\n");
 if(plj110_arg("plj110_pmic_keys",1)!=1)return;
 thread_t t;
 if(kernel_thread_start(worker,NULL,&t)==KERN_SUCCESS)thread_deallocate(t);
 else printf("PLJ110 KEYS: worker creation failed\n");
}