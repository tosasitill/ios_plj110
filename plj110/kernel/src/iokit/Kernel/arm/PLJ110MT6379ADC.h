#ifndef PLJ110_MT6379_ADC_H
#define PLJ110_MT6379_ADC_H

#include <stdint.h>

// mt6379-adc.c and its IIO channel definitions. This is a sideband
// measurement from the PMIC, never total charger input/current or PD proof.
class PLJ110MT6379ADC {
public:
    enum class Channel : uint8_t { BranchIBUS = 5, PDVBUS = 11 };
    struct Sample {
        Channel channel;
        uint64_t epoch, ticket, began, observed, expires;
        uint16_t milli; // mA for branch IBUS, mV for PDVBUS
    };
    static constexpr unsigned Control = 0x14f, Select = 0x155, Report = 0x156;
    static constexpr unsigned ChannelMask = 0x1f;
    static bool supported(Channel c) { return c == Channel::BranchIBUS || c == Channel::PDVBUS; }

    // Every transfer revalidates an independently pinned ADC, real time,
    // shared PMIF, role and power state. Never spin under the PMIF lock.
    template<class Read, class Write, class Sleep>
    static bool run(Channel c, Read read, Write write, Sleep wait, bool &dirty, uint16_t &value) {
        const auto index = static_cast<uint8_t>(c);
        uint8_t cfg = 0, selector = 0, bytes[2] = {};
        if (!supported(c) || !read(Control, &cfg, 1) || cfg ||
            !read(Select, &selector, 1)) return false;
        dirty = true;
        if (!write(Control, index) || !read(Control, &cfg, 1) ||
            cfg != index || !wait(4400)) return false; // witness this conversion start
        // OPPO waits 4.4 ms, then polls every 100 us for at most 1 ms.
        // Bound the count independently of time spent in the bus callbacks.
        for (unsigned i = 0; i <= 10; ++i) {
            if (!read(Control, &cfg, 1) || (cfg & ~ChannelMask)) return false;
            if (!cfg) break;
            if (cfg != index || i == 10 || !wait(100)) return false;
        }
        const uint8_t selected = (selector & ~ChannelMask) | index;
        uint8_t observed = 0;
        if (!read(Select, &observed, 1) || observed != selector ||
            !write(Select, selected) || !wait(1000) ||
            !read(Select, &observed, 1) || observed != selected ||
            !read(Report, bytes, 2) ||
            !read(Control, &cfg, 1) || cfg ||
            !read(Select, &observed, 1) || observed != selected ||
            !write(Select, selector) || !read(Select, &observed, 1) || observed != selector)
            return false;
        dirty = false;
        // OPPO uses be16 × 1000 in IIO processed micro-units. Do not
        // silently clamp, substitute a cell measurement or fill a gap.
        value = uint16_t((unsigned(bytes[0]) << 8) | bytes[1]);
        return true;
    }
};

#endif
