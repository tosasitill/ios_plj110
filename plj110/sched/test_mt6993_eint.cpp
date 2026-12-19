// Feed the actual LK -> ADT handoff to the native EINT dispatch code.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "PLJ110MT6993EINTLayout.h"

using DTEntry = const void *;
static constexpr int kSuccess = 0;
static PLJ110EINTLayout dt;
static bool plj110 = true;
static bool plj110_board() { return plj110; }
static int SecureDTLookupEntry(const void *, const char *name, DTEntry *out) {
    assert(!strcmp(name, "/chosen")); *out = &dt; return 0;
}
static int SecureDTGetProperty(DTEntry chosen, const char *name, const void **p, unsigned *size) {
    assert(chosen == &dt && !strcmp(name, "plj110-mt6993-eint"));
    *p = &dt; *size = sizeof(dt); return 0;
}
#include "PLJ110MT6993EINT.h"
using E = PLJ110MT6993EINT;

struct Fixture {
    E dispatcher;
    uint32_t regs[5][1024] = {};
    E::Bank banks[5] = {};
    bool active = true, fenced = true, lose = false, reject = false;
    unsigned seen[276] = {}, visited = 0, unknown = 0, last = 0;
    Fixture() {
        for (unsigned b=0; b<5; ++b) banks[b] = {dt.base[b],4096,regs[b]};
    }
    bool bind(uint64_t generation=1) {
        return dispatcher.bind({this,
            [](void *p, uint64_t) { return static_cast<Fixture *>(p)->active; },
            [](void *p, const E::Event &e) { return static_cast<Fixture *>(p)->deliver(e); },
            [](void *p, uint64_t) { return static_cast<Fixture *>(p)->fenced; }},
            generation,banks);
    }
    bool dispatch() { return dispatcher.dispatch(this,1,446); }
    bool deliver(const E::Event &e) {
        assert(e.generation == 1 && (e.stat & e.bit()));
        assert(!dispatcher.dispatch(this,1,446) && !dispatcher.stop(this,1));
        if (lose) active = false;
        if (e.reserved()) { ++unknown; return true; }
        assert(e.gpio < 276 && !seen[e.gpio]++);
        ++visited; last = e.gpio;
        if (e.gpio == 61) {
            assert(e.bank == 2 && e.local == 28 && !e.debounceCapable);
            assert(e.trigger() == 8 && !(e.mask & e.bit()));
        }
        if (e.gpio == 38) {
            assert(e.bank == 0 && e.local == 29 && !e.debounceCapable);
            assert(e.trigger() == 2);
        }
        if (e.gpio == 37) assert(e.mask & e.bit());
        return !(reject && e.gpio == 38);
    }
    void signal() {
        regs[0][0] = (1u << 29) | (1u << 28);
        regs[0][0x80/4] = 1u << 28;
        regs[2][0] = regs[2][0x140/4] = 1u << 28;
    }
};
struct OneShot {
    E dispatcher;
    E::Bank banks[5];
    E::Shot captured[2];
    uint32_t regs[5][1024] = {};
    unsigned ops = 0, ignored = 0, fail = 0, accepted = 0, trip = 0;
    bool allow = true;
    OneShot() {
        for (unsigned b=0; b<5; ++b) banks[b] = {dt.base[b],4096,regs[b]};
        regs[0][0] = (1u << 29) | (1u << 28); // SC8547D master + sibling
        regs[2][0] = regs[2][0x140/4] = 1u << 28; // MFD
        assert(dispatcher.bind({this,
            [](void *, uint64_t g) { return g == 7; },
            [](void *p, const E::Event &e) { return static_cast<OneShot *>(p)->deliver(e); },
            [](void *, uint64_t) { return true; },
            [](void *p, const E::Command &c) { return static_cast<OneShot *>(p)->issue(c); }
        },7,banks));
    }
    bool issue(const E::Command &c) {
        ++ops;
        assert(c.event.generation == 7 && c.serial && c.bit == c.event.bit());
        assert((c.event.gpio == 38 && c.event.bank == 0 && c.bit == (1u<<29)) ||
               (c.event.gpio == 61 && c.event.bank == 2 && c.bit == (1u<<28)));
        assert(!dispatcher.stop(this,7));
        if (ops == fail) return false;
        uint32_t *r = regs[c.event.bank];
        uint32_t &mask = r[0x80/4];
        if (c.op == E::Operation::Mask) {
            assert(c.byteOffset == 0xc0 && !(mask & c.bit));
            if (trip != 1) mask |= c.bit;
            if (trip == 2) r[0x300/4] |= c.bit;
        } else if (c.op == E::Operation::Ack) {
            assert(c.byteOffset == 0x40 && (mask & c.bit));
            r[0] &= ~c.bit;
        } else {
            assert(c.op == E::Operation::Rearm && c.byteOffset == 0x100 && (mask & c.bit));
            if (!allow) return false;
            if (trip != 3) mask &= ~c.bit;
        }
        return true;
    }
    bool deliver(const E::Event &e) {
        if (e.gpio == 37) { ++ignored; return true; } // regular sibling path
        const unsigned slot = e.gpio == 38 ? 0 : 1;
        const unsigned type = slot ? 8 : 2;
        E::Shot unused;
        E::Event copy = e;
        assert(!dispatcher.take(this,copy,type,unused));
        assert(!dispatcher.take(&dt,e,type,unused));
        assert(!dispatcher.take(this,e,4,unused));
        if (!dispatcher.take(this,e,type,captured[slot])) return false;
        assert(captured[slot].maskedAfter() & e.bit());
        assert(!dispatcher.take(this,e,type,unused));
        assert(!dispatcher.rearm(this,captured[slot]));
        ++accepted;
        return true;
    }
    ~OneShot() { assert(dispatcher.stop(this,7)); }
};
static void oneShot() {
    {
        OneShot f;
        assert(f.dispatcher.dispatch(&f,7,446) && f.ignored == 1 && f.accepted == 2 && f.ops == 4);
        assert(f.regs[0][0] == (1u<<28) && f.regs[0][0x80/4] == (1u<<29));
        assert(f.captured[0].serial() != f.captured[1].serial());
        assert(!f.dispatcher.rearm(&dt,f.captured[0]));
        f.regs[0][0] |= 1u << 29; // subsequent edge must survive rearm
        assert(f.dispatcher.rearm(&f,f.captured[0]) && !f.dispatcher.rearm(&f,f.captured[0]));
        assert(f.regs[0][0] == ((1u<<29)|(1u<<28)));
        assert(f.dispatcher.rearm(&f,f.captured[1]) && f.ops == 6);
    }
    for (unsigned i=0; i<9; ++i) {
        OneShot f; f.regs[2][0] = 0;
        if (i == 0) f.regs[0][0x80/4] = 1u << 29;
        if (i == 1) f.regs[0][0x200/4] = 1u << 29;
        if (i == 2) f.regs[0][0x140/4] = 1u << 29;
        if (i == 3) f.regs[0][0x300/4] = 1u << 29;
        if (i == 4) f.fail = 1;
        if (i == 5) f.fail = 2;
        if (i == 6) f.trip = 1;
        if (i == 7) f.trip = 2;
        if (i == 8) f.allow = false;
        assert(f.dispatcher.dispatch(&f,7,446) == (i == 8));
        assert(f.ignored == 1 && f.accepted == (i == 8));
        assert(!f.dispatcher.rearm(&f,f.captured[0]));
        unsigned after = f.ops;
        assert(!f.dispatcher.rearm(&f,f.captured[0]) && after == f.ops);
        if (i < 4) assert(!f.ops);
        if (i == 6 || i == 7) assert(f.ops == 1);
        if (i < 8) assert(f.regs[0][0] & (1u<<29));
    }
}
#include "test_mt6993_eint_parent.inc"

int main() {
    assert(fread(&dt,1,sizeof(dt),stdin)==sizeof(dt) && plj110_eint_layout_valid(&dt));
    {
        Fixture f;
        plj110 = false; assert(!f.bind()); plj110 = true;
        dt.pin[0] ^= 0x1000; assert(!f.bind()); dt.pin[0] ^= 0x1000;
        f.banks[2].mapping=f.regs[1];assert(!f.bind()); f.banks[2].mapping=f.regs[2];
        f.banks[1].physical ^= 4;assert(!f.bind());f.banks[1].physical ^= 4;
        assert(f.bind() && !f.bind(2));
        f.signal();
        assert(!f.dispatcher.dispatch(&dt,1,446) && !f.dispatcher.dispatch(&f,1,414));
        assert(!f.dispatcher.dispatch(&f,2,446) && !f.visited);
        for (auto &bank : f.regs) bank[0] = bank[1] = bank[2] = ~0u;
        uint32_t before[5][1024];
        memcpy(before,f.regs,sizeof(before));
        assert(f.dispatch() && f.visited == 213 && f.unknown == 107);
        assert(!memcmp(before,f.regs,sizeof(before)));
        f.fenced = false;
        assert(!f.dispatcher.stop(&f,1) && !f.dispatch() && !f.bind(2));
        f.fenced = true;
        assert(f.dispatcher.stop(&f,1) && !f.bind() && f.bind(2) && !f.dispatch());
        assert(f.dispatcher.stop(&f,2));
    }
    {
        Fixture f; assert(f.bind()); f.signal(); f.reject = true;
        assert(!f.dispatch() && f.visited == 3 && f.last == 61); // no starvation
        assert(!f.dispatch() && f.dispatcher.stop(&f,1));
    }
    {
        Fixture f; assert(f.bind()); f.signal(); f.lose = true;
        assert(!f.dispatch() && f.visited == 1 && f.dispatcher.stop(&f,1));
    }
    oneShot();
    nativeParent();
    irqWithdrawal();
    puts("MT6993: 5 EINT banks, 213 pins, SPI lease, native single-bit backend and drain OK");
}
