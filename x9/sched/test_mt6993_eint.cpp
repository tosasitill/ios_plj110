// Feed the actual LK -> ADT handoff to the native EINT dispatch code.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "X9MT6993EINTLayout.h"

using DTEntry = const void *;
static constexpr int kSuccess = 0;
static X9EINTLayout dt;
static bool x9 = true;
static bool sweet_board_x9() { return x9; }
static int SecureDTLookupEntry(const void *, const char *name, DTEntry *out) {
    assert(!strcmp(name, "/chosen")); *out = &dt; return 0;
}
static int SecureDTGetProperty(DTEntry chosen, const char *name, const void **p, unsigned *size) {
    assert(chosen == &dt && !strcmp(name, "x9-mt6993-eint"));
    *p = &dt; *size = sizeof(dt); return 0;
}
#include "X9MT6993EINT.h"
using E = X9MT6993EINT;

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
int main() {
    assert(fread(&dt,1,sizeof(dt),stdin)==sizeof(dt) && x9_eint_layout_valid(&dt));
    {
        Fixture f;
        x9 = false; assert(!f.bind()); x9 = true;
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
    puts("MT6993: 5 banks, 213 unique pins + all reserved bits, parent drain OK");
}
