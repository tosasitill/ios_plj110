#ifndef PLJ110_MT6379_MFD_H
#define PLJ110_MT6379_MFD_H

#include <stdint.h>

// Source: MT6993 mt6379-core.c / mt6379-spmi.c. One pass of the
// GPIO-EINT MFD threaded handler, not a new owner of the GIC line.
// A shared owner must reserve every sibling before any W1C.
class PLJ110MT6379MFD {
public:
    struct Group { uint8_t indicator, events, mask, first, count; };
    static constexpr unsigned Groups = 10;
    static Group group(unsigned i) {
        const Group map[Groups] = {
            {0x80,0x50,0x90, 0,4}, {0x80,0x57,0x97, 4,2},
            {0x10,0x59,0x99, 6,1}, {0x80,0x5a,0x9a, 7,1},
            {0x02,0x5c,0x9c, 8,1}, {0x20,0x60,0xa0, 9,3},
            {0x40,0x64,0xa4,12,1}, {0x08,0x68,0xa8,13,1},
            {0x02,0x69,0xa9,14,1}, {0x04,0x6a,0xaa,15,1}
        };
        return i < Groups ? map[i] : Group{};
    }
    struct Batch {
        uint64_t shot, deadline;
        uint8_t indicator, pdStat;
        uint8_t masked[16], raw[16], events[16]; // events with hardware masks removed
        uint8_t attempted[16], retired[16]; // incomplete writes stay ambiguous
        bool eusb() const { return indicator & 0x02; }
        // mt6379_irq_handler dispatches these even with indicator clear.
        static bool hardChild(unsigned hwirq) {
            return (hwirq >= 104 && hwirq <= 108) || hwirq == 120 || hwirq == 127;
        }
    };

    // Callback uses the same qualified regulator/PMIF bus for all reads.
    // Registers that were not indicated are never acknowledged.
    template<class Read>
    static bool collect(Batch &b, uint64_t shot, uint64_t expires, Read read) {
        b = {};
        b.shot = shot;
        b.deadline = expires;
        if (!shot || !read(0x0b, b.indicator) || !read(0x8a, b.pdStat)) return false;
        for (unsigned i = 0; i < Groups; ++i) {
            const auto g = group(i);
            if (!(g.indicator & b.indicator) && g.first != 15) continue;
            for (unsigned j = 0; j < g.count; ++j) {
                uint8_t m, e;
                if (!read(g.mask+j, m) || !read(g.events+j, e)) return false;
                b.masked[g.first+j] = m;
                b.raw[g.first+j] = e;
                // PD_STAT can still be live after W1C of the PD event.
                if (g.indicator & b.indicator)
                    b.events[g.first+j] = e & ~m;
            }
        }
        uint8_t ind, pd;
        if (!read(0x0b, ind) || !read(0x8a, pd) ||
            ind != b.indicator || pd != b.pdStat) return false;
        // No claim over unknown PD bits, or a TCPC with pd_evt masked.
        return !(b.events[15] & 0xfe) && !(b.pdStat && (b.masked[15] & 1));
    }
    // RCS retrigger is explicitly bypassed in mt6379-spmi.c for GPIO-EINT.
    // Never send it here. Do not clear a foreign, masked or changed flag.
    template<class Read, class Ack>
    static bool retire(Batch &b, Read read, Ack ack) {
        for (unsigned i = 0; i < Groups; ++i) {
            const auto g = group(i);
            for (unsigned j = 0; j < g.count; ++j) {
                const unsigned idx = g.first+j;
                const uint8_t e = b.events[idx];
                if (!e) continue;
                uint8_t mask, pending;
                if (!read(g.mask+j, mask) || mask != b.masked[idx] ||
                    !read(g.events+j, pending) || (pending & e) != e) return false;
                b.attempted[idx] = e;
                if (!ack(g.events+j, e)) return false;
                b.retired[idx] = e;
            }
        }
        return true;
    }
    static bool eventRegister(unsigned address) {
        for (unsigned i = 0; i < Groups; ++i) {
            const auto g = group(i);
            if (address >= g.events && address < unsigned(g.events)+g.count) return true;
        }
        return false;
    }
    static bool readable(unsigned address) {
        if (address == 0x0b || address == 0x8a || eventRegister(address)) return true;
        for (unsigned i = 0; i < Groups; ++i) {
            const auto g = group(i);
            if (address >= g.mask && address < unsigned(g.mask)+g.count) return true;
        }
        return false;
    }
};

#endif
