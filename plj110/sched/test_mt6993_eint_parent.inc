// Exercise the production GIC lease and EINT register backend with memory
// standing in for the five EINT mappings and distributor. No MMIO in host.
#include "PLJ110MT6993EINTParent.h"
struct DevicePages {
    static unsigned writes;
    static uint64_t cpu;
    static uint32_t read32(const volatile uint32_t *r, unsigned off) { return r[off/4]; }
    static uint64_t read64(const volatile uint32_t *r, unsigned off) {
        return (uint64_t(r[off/4+1])<<32) | r[off/4];
    }
    static uint64_t affinity() { return cpu; }
    static void writeOne(const volatile uint32_t *r, unsigned off, uint32_t bit) {
        ++writes;
        assert(bit && !(bit & (bit-1)));
        auto *v = const_cast<uint32_t *>(r);
        if (off >= 0xc0 && off < 0xcc) v[(off-0xc0+0x80)/4] |= bit;
        else if (off >= 0x40 && off < 0x4c) v[(off-0x40)/4] &= ~bit;
        else if (off >= 0x100 && off < 0x10c) v[(off-0x100+0x80)/4] &= ~bit;
        else assert(false);
    }
};
unsigned DevicePages::writes;
uint64_t DevicePages::cpu;
struct MFDHostIRQ {
    using Parent = PLJ110MT6993EINTParent<DevicePages>;
    static constexpr unsigned N = PLJ110MT6993GICLease::IntID;
    static constexpr unsigned Bit = 1u << (N%32), Word = 4*(N/32);
    PLJ110MT6993GICLease gicLease;
    Parent irq;
    Parent::Resources r = {};
    uint32_t gic[0x40000/4] __attribute__((aligned(8))) = {};
    uint32_t regs[5][1024] = {};
    E::Shot pd, vendor;
    bool owns = true, fenced = true, acquire = true, inside = false, finished = false;
    unsigned omit = 999;
    unsigned other = 0, faults = 0, deliveries = 0;
    void unpark() { gic[(0x100+Word)/4] |= Bit; gic[(0x300+Word)/4] |= Bit; }
    void park() { gic[(0x100+Word)/4] &= ~Bit; gic[(0x300+Word)/4] &= ~Bit; }
    MFDHostIRQ() {
        DevicePages::writes = 0;
        DevicePages::cpu = 0x700;
        gic[0] = 0x12;
        gic[1] = 14;
        gic[(0x6000+8*N)/4] = 0x700;
        r.gicBase = dt.gicd; r.gicBytes = 0x40000; r.gic = gic; r.cpuAffinity = 0x700;
        for (unsigned i = 0; i < 5; ++i) {
            r.banks[i] = {dt.base[i],4096,regs[i]};
            for (unsigned j = 0; j < 3; ++j) regs[i][0x80/4+j] = ~0u;
        }
        regs[0][0x80/4] &= ~(1u<<29);
        regs[2][0x80/4] &= ~(1u<<28);
        regs[0][0] = (1u<<28) | (1u<<29); // a sibling and the SC8547D IRQ
        regs[2][0] = regs[2][0x140/4] = 1u<<28; // TCPC MFD
    }
    bool bind(uint32_t gen=1) {
        return irq.bind(gicLease,{
            this,[](void *p,uint32_t) { return self(p).owns; },
            [](void *p,uint32_t) {
                auto &s = self(p);
                assert(!s.inside);
                s.inside = s.acquire;
                return s.inside;
            },
            [](void *p,uint32_t) { assert(self(p).inside); self(p).inside = false; },
            [](void *p,const E::Event &e) {
                auto &s = self(p);
                assert(s.inside);
                ++s.deliveries;
                if (e.gpio == 61) return s.irq.take(e,8,s.pd);
                if (e.gpio == 38) return s.irq.take(e,2,s.vendor);
                ++s.other;
                return true;
            },
            [](void *p,unsigned gpio,unsigned,unsigned) {
                return gpio != self(p).omit && (gpio == 37 || gpio == 38 || gpio == 61);
            },
            [](void *p,const E::Command &c) {
                auto &s = self(p);
                assert(c.event.gpio == 61 || c.event.gpio == 38);
                if (c.op == E::Operation::Rearm) return s.finished && !s.inside;
                return s.inside;
            },
            [](void *p,uint32_t) { ++self(p).faults; self(p).park(); },
            [](void *p,uint32_t) { return self(p).fenced; }},gen,r);
    }
    static MFDHostIRQ &self(void *v) { return *static_cast<MFDHostIRQ *>(v); }
};

static void nativeParent() {
    {
        MFDHostIRQ f;
        assert(!f.gicLease.handle(446) && !f.gicLease.handle(414));
        assert(f.bind() && f.irq.domain().live(1));
        f.unpark();
        assert(!f.gicLease.handle(445) && !f.gicLease.handle(328));
        assert(f.gicLease.handle(446) && f.other == 1 && f.deliveries == 3);
        assert(DevicePages::writes == 4 && !f.faults && !f.inside);
        assert(f.irq.domain().lineMatches(1,61,f.pd.serial()) &&
               f.irq.domain().lineMatches(1,38,f.vendor.serial()));
        f.finished = true;
        f.regs[2][0] |= 1u << 28;
        assert(f.irq.rearm(f.pd) && !f.irq.rearm(f.pd) && f.irq.rearm(f.vendor));
        assert(DevicePages::writes == 6 && (f.regs[2][0] & (1u<<28)));
        assert(!f.irq.stop()); // no disarm behind a live physical distributor
        f.park();
        f.fenced = false;
        assert(!f.irq.stop());
        f.fenced = true;
        assert(f.irq.stop() && !f.gicLease.handle(446));
        assert(!f.bind() && f.bind(2) && f.irq.stop());
    }
    for (unsigned i = 0; i < 11; ++i) {
        MFDHostIRQ f;
        switch (i) {
            case 0: f.gic[0] |= 1u<<31; break;
            case 1: f.gic[1] = 4; break;
            case 2: f.gic[(0x6000+8*f.N)/4] = 1u<<31; break; // IRM / not fixed affinity
            case 3: f.gic[(0xc00+(f.N/16)*4)/4] = 2u<<((f.N%16)*2); break;
            case 4: f.gic[(0x200+f.Word)/4] = f.Bit; break;
            case 5: f.gic[(0x300+f.Word)/4] = f.Bit; break;
            case 6: f.gic[(0x100+f.Word)/4] = f.Bit; break;
            case 7: f.owns = false; break;
            case 8: f.omit = 37; break; // pending, even though masked
            case 9: f.regs[1][0x80/4] &= ~1u; break; // unowned unmasked line
            case 10: f.regs[4][0] |= 1u<<31; break; // reserved pending bit
        }
        assert(!f.bind() && !f.gicLease.handle(446) && !DevicePages::writes);
    }
    for (unsigned i = 0; i < 4; ++i) {
        MFDHostIRQ f;
        assert(f.bind());
        f.unpark();
        if (i == 0) f.acquire = false;
        if (i == 1) ++DevicePages::cpu;
        if (i == 2) f.gic[(0x300+f.Word)/4] = 0;
        if (i == 3) f.regs[2][0x200/4] = 1u<<28; // synthetic IRQ not a valid charging Shot
        assert(f.gicLease.handle(446) && f.faults == 1 && !f.irq.domain().live(1));
        assert(!f.irq.rearm(f.vendor));
        if (i != 3) assert(!DevicePages::writes && !f.deliveries);
        assert(!f.inside && f.irq.stop() && !f.gicLease.handle(446));
    }
}

static void irqWithdrawal() {
    PLJ110MT6993GICLease lease;
    struct Holder { PLJ110MT6993GICLease *lease; unsigned serviced; } h{&lease,0};
    const PLJ110MT6993GICLease::Endpoint e{&h,[](void *ctx) {
        auto &s = *static_cast<Holder *>(ctx);
        ++s.serviced;
        // A reader is in flight. Its generation is closed but cannot be
        // freed, and the lease may not yet be transferred.
        assert(!s.lease->withdraw(&s,1) && !s.lease->handle(446));
        assert(!s.lease->release(&s,1));
    }};
    assert(lease.publish(e,1));
    assert(!lease.withdraw(&lease,1) && lease.handle(446) && h.serviced == 1);
    assert(!lease.publish(e,2) && lease.withdraw(&h,1) && lease.release(&h,1));
    assert(!lease.publish(e,1) && !lease.handle(446));
    assert(lease.publish(e,2) && lease.withdraw(&h,2) && lease.release(&h,2));
}
