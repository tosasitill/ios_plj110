#ifndef PLJ110_MT6379_POWER_GUARD_H
#define PLJ110_MT6379_POWER_GUARD_H

#include <stdint.h>

// An independent negative gate. Stock mt6379-charger.h and
// include/dt-bindings/mfd/mt6379.h. Never interprets a clean snapshot as
// thermal, battery, cable, watchdog or conversion-path admission.
class PLJ110MT6379PowerGuard {
public:
    struct Trip { uint8_t reg, index, mask; };
    static constexpr unsigned Trips = 7;
    static Trip trip(unsigned i) {
        const Trip table[Trips] = {
            {0x50,0,0x02}, // detach
            {0x51,1,0x3f}, // VBUS/BAT/SYS OV, timeout, BUS UV, thermal
            {0x52,2,0xc1}, // system short, digital thermal, watchdog
            {0x53,3,0x07}, // OTG fault, low-battery and current events
            {0x58,5,0x03}, // wired detect UV / OV
            {0x59,6,0x08}, // ADC battery monitor OV
            {0x5c,8,0xe7}, // OTP, VDDA UV/OV, ship
        };
        return i < Trips ? table[i] : Trip{};
    }
    static bool pending(const uint8_t (&flags)[16]) {
        for (unsigned i = 0; i < Trips; ++i) {
            const auto t = trip(i);
            if (flags[t.index] & t.mask) return true;
        }
        return false;
    }
    template<class Read>
    static bool sample(Read read) {
        uint8_t start, finish, state;
        if (!read(0x78,start) || !(start & 4) || !read(0x121,state) ||
            (state & 0xf) > 7) return false; // exclude FAULT, OTG and unknown encodings
        // No W1C and no masking/re-enable. Masked protective events
        // also block: lack of interrupt delivery is not lack of a fault.
        for (unsigned i = 0; i < Trips; ++i) {
            const auto t = trip(i);
            uint8_t e;
            if (!read(t.reg,e) || (e & t.mask)) return false;
        }
        return read(0x78,finish) && start == finish;
    }
};
#endif
