/* Board-worker readiness and explicit ownership lifecycle for launch/BlueTool.
 * These calls never send userland HCI, reset or download controller firmware. */
#ifndef PLJ110_BOOTSTRAP16_H
#define PLJ110_BOOTSTRAP16_H
#include <stdint.h>
int plj110_bootstrap16_status(void);
int plj110_bootstrap16_wait(uint32_t seconds);
/* Synchronous worker request. Success is followed by authoritative readback;
 * permission errors, rejected sleeps and uncertain ownership stay failures.
 * sleep requires a closed/empty native transport, as enforced by the kernel. */
int plj110_bootstrap16_resume(void);
int plj110_bootstrap16_sleep(void);
/* stderr plus kern.plj110_bt_note (launchd jobs' stderr is /dev/null). */
void plj110_bt_note(const char *format, ...) __attribute__((format(printf, 1, 2)));
#endif
