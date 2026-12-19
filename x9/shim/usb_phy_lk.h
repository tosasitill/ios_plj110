#pragma once
#include <stdint.h>
/* Callbacks keep the exact stock LK recovery sequence host-testable. */
void plj110_usb_phy_recover(void *, uint32_t (*)(void *, uintptr_t),
                        void (*)(void *, uintptr_t, uint32_t),
                        void (*)(void *, unsigned));
/* Captured PLJ110 XS-PHY USB2 core power-on; refclk-sel=true, hwpll-mode=false
 * as in the captured DT. Preserve external repeater and calibration settings. */
void plj110_usb_phy_power_on(void *, uint32_t (*)(void *, uintptr_t),
                         void (*)(void *, uintptr_t, uint32_t),
                         void (*)(void *, unsigned));
/* Reset only the UDC device module after PHY recovery, as stock LK does. */
void plj110_usb_device_reset(void *, uint32_t (*)(void *, uintptr_t),
                          void (*)(void *, uintptr_t, uint32_t),
                          void (*)(void *, unsigned));
