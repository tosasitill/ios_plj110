// Only the platform primitives and trusted owner are emulated. The parent,
// transport, SOP parser, sink and policy run unmodified in one translation unit.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

static unsigned gaugePMIF = 1, gaugeType = 0x4231;
struct SWINF {
    bool board = true, enabled = true, lockFail = false, lock = false;
    bool lockOverrun = false, staged = false, writeNeedsDelay = false;
    int diagnostic = 0;
    unsigned locks = 0, unlocks = 0, retired = 0, spacing = 0, waits = 0;
    unsigned commands = 0, writes = 0, triggers = 0, approvals = 0, clearMask = 0;
    unsigned status = 0, receive = 0, payload = 0, nack = ~0u, timeout = ~0u;
    uint64_t now = 1;
    uint8_t pmic[0x500] = {};
    SWINF() {
        pmic[0] = 0x75;
        pmic[0x400] = 0xcf; pmic[0x401] = 0x29;
        pmic[0x402] = 0x79; pmic[0x403] = 0x63;
        pmic[0x412] = 0x7d; pmic[0x413] = 0x8e;
        pmic[0x41a] = 0x0a; pmic[0x41d] = 1; pmic[0x49f] = 0x20;
        pmic[0x42e] = 2; pmic[0x42f] = 0x21;
    }
};
static SWINF bus;
static bool sweet_board_x9() { return bus.board; }
static int sweet_x9_arg(const char *k, int fallback) {
    assert(!strcmp(k, "x9_tcpc_ro") && !fallback); return bus.diagnostic;
}
static int X9PMIFAcquire() {
    assert(!bus.lock);
    if (bus.lockFail) return -1;
    bus.lock = true; ++bus.locks;
    if (bus.lockOverrun) bus.now += 20;
    return 0;
}
static void X9PMIFRelease() {
    assert(bus.lock && !bus.staged && !bus.writeNeedsDelay);
    bus.lock = false; ++bus.unlocks;
}
static void IODelay(unsigned us) {
    assert(bus.lock);
    if (us == 9) {
        assert(bus.writeNeedsDelay); ++bus.spacing; bus.writeNeedsDelay = false;
    } else { assert(us == 1); ++bus.waits; }
}
static uint32_t gr(unsigned base, unsigned off) {
    assert(base == gaugePMIF && base && bus.lock);
    if (off == 0) return bus.enabled;
    if (off == 0x8a8) return bus.status;
    assert(off == 0x894 && (bus.status & 14) == 12);
    return bus.receive;
}
static void gw(unsigned base, unsigned off, uint32_t value) {
    assert(base == gaugePMIF && base && bus.lock);
    if (off == 0x8a4) {
        assert(value == 1 && (bus.status & 14) == 12);
        bus.status = 0; ++bus.retired; return;
    }
    assert(!bus.status);
    if (off == 0x884) {
        assert(!bus.staged); bus.payload = value; bus.staged = true; return;
    }
    assert(off == 0x880);
    ++bus.commands;
    const bool write = (value & (1u << 29)) != 0;
    const unsigned n = ((value >> 16) & 255) + 1;
    const unsigned reg = value & 0xffff;
    assert((value >> 24) == (write ? 0xee : 0xce) && n <= 2 && reg + n <= sizeof(bus.pmic));
    assert(bus.staged == write);
    if (write) {
        bus.staged = false;
        bus.writeNeedsDelay = true;
        ++bus.writes;
        assert(bus.payload < (1u << (8 * n)));
        if (reg == 0x410) {
            assert(n == 2 && bus.payload && !(bus.payload & ~0x74u));
            bus.clearMask = bus.payload;
            bus.pmic[reg] &= (uint8_t)~bus.payload;
        } else {
            assert((reg == 0x450 && n == 1 && bus.payload == 0x20) ||
                   (reg == 0x457 && n == 1) ||
                   ((reg == 0x451 || reg == 0x453 || reg == 0x455) && n == 2));
            if (reg == 0x450) { ++bus.triggers; assert(bus.approvals == bus.triggers); }
            bus.pmic[reg] = (uint8_t)bus.payload;
            if (n == 2) bus.pmic[reg + 1] = (uint8_t)(bus.payload >> 8);
        }
        bus.status = 0;
    } else {
        assert((n == 1 && (reg == 0 || reg == 0x6a || reg == 0x8a || reg == 0xdf ||
               reg == 0x41d || reg == 0x41f || reg == 0x49f)) ||
               (n == 2 && (reg == 0x400 || reg == 0x402 || reg == 0x419 || reg == 0x42e ||
               reg == 0x410 || reg == 0x412 || (reg >= 0x430 && reg <= 0x44e && !(reg & 1)))));
        bus.receive = bus.pmic[reg] | ((unsigned)bus.pmic[reg + 1] << 8) | 0xabcd0000u;
        bus.status = 12;
    }
    if (reg == bus.nack) bus.status |= 1u << 18;
    if (reg == bus.timeout) bus.status = 2;
}

#include "X9MT6379Route.h"
#include "X9MT6993EINTLayout.h"
#include <utility>
static constexpr int kSuccess = 0;
using DTEntry = const void *;
static X9MT6379Topology topology;
static X9EINTLayout matrix;
static unsigned routeSize;
static int SecureDTLookupEntry(const void *, const char *name, DTEntry *out) {
    assert(!bus.lock && !strcmp(name, "/chosen")); *out = &topology; return 0;
}
static int SecureDTGetProperty(DTEntry chosen, const char *key, const void **v, unsigned *n) {
    assert(!bus.lock && chosen == &topology);
    if (!strcmp(key, X9_EINT_KEY)) {
        *v = &matrix; *n = sizeof(matrix); return 0;
    }
    assert(!strcmp(key, "x9-mt6379-route"));
    *v = &topology; *n = routeSize; return 0;
}
#include "X9MT6379PMIF.inc"

using PM = X9MT6379PMIF;
using Key = PM::Key;
using P = PM::Policy;
using R = PM::Sink::Result;
using Access = PM::Access;
struct Fixture {
    X9ChargePortLease port;
    Key session = {};
    unsigned claims = 0, stops = 0, finishes = 0;
    bool replay = false, finish = true, fenced = true;
    PM::Route route = {414, 4, 2, 0x13080000, 28, 61, 8, 120};
    bool allow = true, preempt = false, clockOverrun = false, fault = false;
    Access deny = Access::Trigger;
    using E = X9MT6993EINT;
    E domain;
    E::Shot active;
    E::Bank banks[5];
    uint32_t regs[5][1024] = {};
    PM::Notice captured;
    bool domainOpen = true, allowRearm = true;
    unsigned masks = 0, acks = 0, rearms = 0;
    PM parent;
    explicit Fixture(bool readOnly = false) : parent(port, owner()) {
        bus = {}; gaugeType = 0x4231; gaugePMIF = 1;
        topology = {1, 0x6800000, 0x1c018000, 14, route}; routeSize = sizeof(topology);
        matrix = {1,0x6800000,414,4,{0x12080000,0x12880000,0x13080000,0x13850000,0x1c54a000},{},0};
        for (unsigned i = 0; i < 213; i++) matrix.pin[i] = i;
        std::swap(matrix.pin[28],matrix.pin[37]); std::swap(matrix.pin[29],matrix.pin[38]);
        std::swap(matrix.pin[146],matrix.pin[61]);
        for (unsigned i = 0; i < 5; i++) banks[i] = {matrix.base[i],4096,regs[i]};
        regs[2][0x140/4] = 1u << 28;
        E::Parent source = {this,
            [](void *, uint64_t generation) { return generation == 17; },
            [](void *p, const E::Event &e) {
                Fixture &f = get(p);
                if (!f.domain.take(&f, e, e.trigger(), f.active)) return false;
                PM::Notice bad;
                assert(!f.parent.capture(&bus, f.session, f.active, 1, 6, bad));
                assert(!f.parent.capture(&f, {1, 42}, f.active, 1, 6, bad));
                assert(!f.parent.capture(&f, {42, f.session.ticket}, f.active, 1, 6, bad));
                bool ok = f.parent.capture(&f,f.session,f.active,bus.now,bus.now+5,f.captured);
                assert(!f.parent.capture(&f,f.session,f.active,bus.now,bus.now+5,bad));
                return ok;
            },
            [](void *, uint64_t) { return true; },
            [](void *p,const E::Command &c) {
                assert(!bus.lock);
                Fixture &f = get(p);
                uint32_t *r = f.regs[c.event.bank];
                if (c.op == E::Operation::Mask) { r[0x80/4] |= c.bit; ++f.masks; }
                if (c.op == E::Operation::Ack) { r[0] &= ~c.bit; ++f.acks; }
                if (c.op == E::Operation::Rearm && !f.allowRearm) return false;
                if (c.op == E::Operation::Rearm) { r[0x80/4] &= ~c.bit; ++f.rearms; }
                return true;
            }};
        if (readOnly) source.issue = nullptr;
        assert(domain.bind(source,17,banks));
        port.setUsbPriority(false);
    }
    ~Fixture() {
        if (domainOpen) assert(domain.stop(this,17));
        assert(!bus.lock && bus.locks == bus.unlocks && bus.spacing == bus.writes);
    }
    static Fixture &get(void *p) { return *static_cast<Fixture *>(p); }
    PM::Owner owner() {
        return {this, [](void *) { return bus.now; },
            [](void *p, Key k, PM::Sink::Link &link, PM::Route &route) {
                assert(!bus.lock); auto &f = get(p); f.session = k; ++f.claims;
                route = f.route;
                link = {14, 2, 0, 0, true, true, true, true, false, false, false, 7, 10, 20, 500};
                return true;
            },
            [](void *p, Key k, uint8_t events, bool replay) {
                assert(!bus.lock && events == bus.pmic[0x6a]);
                auto &f = get(p); assert(k.ticket == f.session.ticket);
                ++f.finishes; f.replay = replay; return f.finish;
            },
            [](void *p, Key k) {
                auto &f = get(p);
                return f.port.owns(X9ChargePortMode::PD, k.epoch, k.ticket);
            },
            [](void *, Key k, P::Grant &g) {
                assert(!bus.lock);
                g = {k.epoch, bus.now, 1000, 5000, 500, 5000, 500, 500, 40, 60, true, true, true};
                return true;
            },
            [](void *p, Key k, Access a, const P::Request *r) {
                auto &f = get(p); assert(bus.lock);
                if (a == Access::Trigger || a == Access::Stage) {
                    assert(r && r->epoch == k.epoch && r->ticket == k.ticket);
                    assert(r->mv == 5000 && r->ma == 500 && r->position == 2);
                } else assert(!r);
                if (!f.allow && a == f.deny) return false;
                if (a == Access::Trigger) {
                    if (f.preempt) f.port.setUsbPriority(true);
                    if (f.clockOverrun) bus.now += 10;
                    if (f.fault) return false;
                    ++bus.approvals;
                }
                return true;
            },
            [](void *, Key k, P::PD::Readback &rb) {
                assert(!bus.lock);
                rb = {k.epoch, bus.now, 800, 1, 2, 5000, 500, P::PD::PPS, true, true};
                return true;
            },
            [](void *p, Key k, P::End, P::Fence &fence) {
                assert(!bus.lock); ++get(p).stops;
                fence = {k.epoch, k.ticket, bus.now, bus.now + 20, true};
                return get(p).fenced;
            }, &domain, 17};
    }
    R start() { return parent.attach(1, bus.now, bus.now + 10); }
    PM::Notice edge() {
        regs[2][0] |= 1u << 28;
        assert(domain.dispatch(this,17,446));
        PM::Notice bad;
        assert(!parent.capture(this,session,active,bus.now,bus.now+5,bad));
        return captured;
    }
    R service(const PM::Notice &notice) {
        R r = parent.service(notice);
        if (r == R::Pending || r == R::Fixed || r == R::PPS)
            assert(domain.rearm(this,active));
        return r;
    }
    R inject(const uint8_t *bytes, unsigned n, bool tx = false) {
        ++bus.now;
        memcpy(bus.pmic + 0x430, bytes, n);
        bus.pmic[0x410] |= tx ? 0x44 : 4;
        bus.pmic[0x8a] = 1;
        return service(edge());
    }
    R source() {
        uint8_t b[] = {11, 0, 0xa1, 0x21, 0x32, 0x90, 0x01, 0, 0x0a, 0x21, 0x76, 0xc0};
        return inject(b, sizeof(b));
    }
};
static void handshake() {
    Fixture f;
    bus.pmic[0x6a] = 0; // MFD thread cleared this before the PD child
    assert(f.start() == R::Pending && bus.commands == 11 && bus.retired == 11);
    assert(f.source() == R::Pending && bus.triggers == 1 && bus.clearMask == 4);
    const uint8_t expected[] = {0x20, 6, 0x82, 0x10, 0x0a, 0xf4, 1, 0x20};
    assert(!memcmp(bus.pmic + 0x450, expected, sizeof(expected)));
    uint8_t accept[] = {3, 0, 0xa3, 3};
    uint8_t ready[] = {3, 0, 0xa6, 5};
    assert(f.inject(accept, sizeof(accept), true) == R::Pending && bus.clearMask == 0x44);
    assert(f.inject(ready, sizeof(ready)) == R::PPS && bus.clearMask == 4);
    assert(f.finishes == 3 && !f.replay && bus.retired == bus.commands - bus.writes);
    assert(bus.writes == 8 && !f.parent.quarantined());
    assert(f.masks == 3 && f.acks == 3 && f.rearms == 3);
    assert(f.parent.cancel() == R::Off);
}
static void gate() {
    for (int i = 0; i < 9; ++i) {
        Fixture f;
        if (i == 0) bus.board = false;
        if (i == 1) gaugePMIF = 0;
        if (i == 2) gaugeType = 0;
        if (i == 3) bus.diagnostic = 1;
        if (i == 4) bus.lockFail = true;
        if (i == 5) bus.enabled = false;
        if (i == 6) bus.lockOverrun = true;
        if (i == 7) bus.pmic[0] = 0x74;
        if (i == 8) bus.pmic[0x402] = 0;
        assert(f.start() == R::Off && !bus.writes && !f.port.busy());
        if (i < 7) assert(!bus.commands);
        if (i < 4) assert(!f.claims);
    }
    Fixture f; auto ops = f.owner(); ops.permitLocked = nullptr;
    PM absent(f.port, ops);
    assert(absent.attach(1, 1, 2) == R::Off && !bus.commands && !f.claims);
}
static void denial() {
    for (Access a : {Access::Status, Access::Receive, Access::Acknowledge,
                     Access::Stage, Access::Trigger, Access::Interrupt, Access::Receiver}) {
        Fixture f; assert(f.start() == R::Pending);
        f.allow = false; f.deny = a;
        assert(f.source() == R::Off && !bus.triggers && f.stops == 1);
        if (a == Access::Acknowledge) assert(!bus.writes && (bus.pmic[0x410] & 4));
    }
    for (int i = 0; i < 3; ++i) {
        Fixture f; assert(f.start() == R::Pending);
        f.clockOverrun = i == 0; f.preempt = i == 1; f.fault = i == 2;
        assert(f.source() == R::Off && !bus.triggers);
    }
}
static void busErrors() {
    for (int i = 0; i < 6; ++i) {
        Fixture f;
        if (i == 0) bus.status = 12; // foreign pending read
        if (i == 1) bus.status = 1u << 18;
        if (i == 2) bus.timeout = 0;
        if (i == 3) bus.nack = 0x400;
        if (i >= 4) {
            assert(f.start() == R::Pending);
            if (i == 4) bus.timeout = 0x455;
            if (i == 5) bus.nack = 0x453;
            assert(f.source() == R::Off);
        } else assert(f.start() == R::Off);
        assert(f.parent.quarantined() && !bus.triggers && !f.port.busy());
        if (i <= 2) assert(!bus.retired);
        if (i == 3) assert(bus.retired == 2);
        if (i == 0 || i == 2 || i == 4) assert(bus.waits == 1000);
        unsigned before = bus.commands; bus.status = 0;
        assert(f.parent.attach(2, bus.now, bus.now + 10) == R::Off);
        assert(bus.commands == before && f.claims == 1);
    }
}
static void interrupts() {
    {
        Fixture f(true); // no authorized mask/ack operation
        assert(f.start() == R::Off && !f.claims && !bus.commands);
    }
    {
        Fixture f; assert(f.start() == R::Pending);
        auto n = f.edge();
        unsigned before = bus.commands;
        assert(f.domain.rearm(&f,f.active)); // faulty provider: rearmed too early
        assert(f.parent.service(n) == R::Off && bus.commands == before && !bus.writes);
    }
    {
        Fixture f; assert(f.start() == R::Pending);
        assert(f.parent.service(f.edge()) == R::Pending);
        unsigned before = bus.commands;
        f.allowRearm = false;
        assert(!f.domain.rearm(&f,f.active));
        assert(!f.domain.lineMatches(17,61,0) && f.domain.lineMatches(17,38,0));
        assert(!f.domain.lineMatches(17,61,UINT64_MAX));
        assert(f.parent.tick() == R::Off && bus.commands == before && !bus.writes);
    }
    for (int i=0; i<2; ++i) {
        Fixture f;
        if (i) assert(f.start() == R::Pending);
        assert(f.domain.stop(&f,17)); f.domainOpen = false;
        unsigned before = bus.commands;
        assert((i ? f.parent.tick() : f.start()) == R::Off && bus.commands == before);
        assert(f.claims == unsigned(i) && !f.port.busy());
    }
    for (int i=0; i<2; ++i) {
        Fixture f; assert(f.start() == R::Pending);
        // Valid EINT shot for another pin, or GPIO61 at the wrong trigger.
        f.regs[2][0x140/4] = 0;
        f.regs[i ? 2 : 0][0] = 1u << (i ? 28 : 29);
        unsigned before = bus.commands;
        assert(!f.domain.dispatch(&f,17,446));
        assert(f.parent.tick() == R::Off && bus.commands == before && !bus.writes);
    }
    for (unsigned i = 0; i < sizeof(topology) + 1; ++i) {
        Fixture f;
        if (i == sizeof(topology)) --routeSize;
        else reinterpret_cast<uint8_t *>(&topology)[i] ^= 1u;
        assert(f.start() == R::Off && !f.claims && !bus.commands && !f.port.busy());
    }
    for (unsigned i = 0; i != 8; ++i) {
        Fixture f;
        unsigned *field[] = {&f.route.spi, &f.route.spiType, &f.route.instance, &f.route.bankBase,
                             &f.route.local, &f.route.gpio, &f.route.gpioType, &f.route.mfd};
        ++*field[i];
        assert(f.start() == R::Off && f.stops == 1 && !bus.commands && !f.port.busy());
    }
    {
        Fixture f;
        PM::Notice notice;
        assert(f.start() == R::Pending);
        unsigned before = bus.commands;
        assert(!f.parent.capture(&bus, f.session, f.active, 1, 6, notice));
        assert(!f.parent.capture(&f, f.session, f.active, 1, 6, notice));
        assert(!f.parent.capture(&f, {1, 42}, f.active, 1, 6, notice));
        bus.pmic[0x6a] = 1;
        auto foreign = f.edge();
        assert(bus.commands == before && !bus.lock);
        assert(f.service(foreign) == R::Pending && !f.finishes);
        assert(bus.commands == before + 2 && !bus.writes && bus.pmic[0x6a] == 1);
        bus.pmic[0xdf] = 0x81;
        assert(f.source() == R::Pending && f.replay && f.finishes == 1 && bus.triggers == 1);
        assert(bus.pmic[0xdf] == 0x81 && bus.pmic[0x6a] == 1);
        assert(f.parent.service(foreign) == R::Off && !f.port.busy());
        assert(!f.parent.capture(&f, f.session, f.active, 2, 6, notice));
    }
    for (int i = 0; i < 7; ++i) {
        Fixture f; assert(f.start() == R::Pending);
        if (i == 0) bus.pmic[0x411] = 0x04; // overflow
        if (i == 1) bus.nack = 0x8a;
        if (i == 2) bus.pmic[0x410] = 8; // simultaneous hard reset
        if (i == 3) bus.pmic[0x411] = 0x80; // unsupported vendor event
        if (i == 4) bus.pmic[0x410] = 0x40; // no in-flight TX
        if (i == 5) f.port.setUsbPriority(true);
        if (i == 6) { auto n = f.edge(); bus.now += 5; assert(f.parent.service(n) == R::Off); }
        else assert(f.source() == R::Off);
        assert(!bus.writes && !f.port.busy() && !f.finishes);
    }
    {
        Fixture f; assert(f.start() == R::Pending);
        f.finish = f.fenced = false;
        assert(f.source() == R::Draining && f.port.busy());
        PM::Notice n;
        assert(!f.parent.capture(&f, f.session, f.active, 2, 6, n));
        f.fenced = true;
        assert(f.parent.cancel() == R::Off && !f.port.busy());
    }
    {
        Fixture f; assert(f.start() == R::Pending);
        (void)f.edge();
        assert(f.parent.tick() == R::Off && !bus.writes);
    }
}
static void receiver() {
    struct Change { unsigned reg; uint8_t bad; };
    const Change changes[] = {
        {0x412, 0x75}, {0x413, 0x0e}, {0x419, 1}, {0x419, 2}, {0x41a, 0x09},
        {0x41a, 0x4a}, {0x41d, 0x21}, {0x41d, 0}, {0x41d, 5}, {0x41f, 1},
        {0x49f, 0}, {0x49f, 0x22}, {0x49f, 0x24}, {0x42e, 3}, {0x42e, 4},
        {0x42e, 10}, {0x42f, 0}, {0x42f, 1}, {0x42f, 0x23}
    };
    for (const auto &c : changes) {
        for (unsigned stage = 0; stage < 3; ++stage) {
            Fixture f;
            if (stage) assert(f.start() == R::Pending);
            bus.pmic[c.reg] = c.bad;
            assert((stage == 0 ? f.start() : stage == 1 ? f.source() : f.parent.tick()) == R::Off);
            assert(!bus.writes && !f.port.busy() && f.stops == 1 && bus.pmic[c.reg] == c.bad);
        }
    }
    {
        Fixture f;
        bus.pmic[0x419] = 1; bus.pmic[0x41a] = 0x4a; bus.pmic[0x41d] = 0x14;
        assert(f.start() == R::Pending && f.source() == R::Pending);
        Key old = f.session;
        auto pending = f.edge();
        assert(f.parent.detach(old) == R::Off && !f.port.busy());
        assert(f.start() == R::Off); // same attach epoch cannot restart
        assert(f.parent.attach(2, bus.now, bus.now + 10) == R::Off); // previous Shot not drained
        assert(f.domain.rearm(&f,f.active)); // owner retired the cancelled work
        assert(f.parent.attach(3, bus.now, bus.now + 10) == R::Pending);
        PM::Notice n;
        assert(!f.parent.capture(&f, old, f.active, 2, 6, n));
        assert(f.parent.service(pending) == R::Off && !f.port.busy());
    }
    {
        Fixture f;
        assert(f.start() == R::Pending && f.source() == R::Pending);
        const unsigned count = bus.writes;
        bus.pmic[0x42f] = 0; // receiver reset while Request in flight
        bus.pmic[0x410] = 0x40;
        assert(f.parent.service(f.edge()) == R::Off && f.parent.error() == PM::Error::Reset);
        assert(bus.pmic[0x410] == 0x40 && bus.writes == count && !f.port.busy());
    }
}
int main() {
    receiver();
    interrupts();
    handshake();
    gate();
    denial();
    busErrors();
    std::puts("MT6993 SWINF2 -> MT6379 regmap -> TCPCI -> PD policy: OK");
}
