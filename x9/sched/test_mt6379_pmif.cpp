// Only the platform primitives and trusted owner are emulated. The parent,
// transport, SOP parser, sink and policy run unmodified in one translation unit.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "PLJ110MT6379MFD.h"
#include "PLJ110MT6379ADC.h"

static unsigned gaugePMIF = 1, gaugeType = 0x4231;
struct SWINF {
    bool board = true, enabled = true, lockFail = false, lock = false;
    bool lockOverrun = false, staged = false, writeNeedsDelay = false;
    int diagnostic = 0;
    unsigned locks = 0, unlocks = 0, retired = 0, spacing = 0, waits = 0;
    unsigned commands = 0, writes = 0, triggers = 0, approvals = 0, clearMask = 0;
    unsigned eventAcks = 0, adcPins = 0, adcFinishes = 0, adcStarts = 0, adcDelay = 0;
    bool adcHeld = false, adcQuiet = true, adcStuck = false, adcSlow = false, adcNotStarted = false;
    unsigned status = 0, receive = 0, payload = 0, nack = ~0u, timeout = ~0u, nackWrite = ~0u;
    uint64_t now = 1;
    uint8_t pmic[0x500] = {};
    SWINF() {
        pmic[0] = 0x75;
        pmic[0x78] = 4; pmic[0x121] = 4;
        pmic[0x491] = 4; pmic[0x492] = 0x37;
        pmic[0x400] = 0xcf; pmic[0x401] = 0x29;
        pmic[0x402] = 0x79; pmic[0x403] = 0x63;
        pmic[0x412] = 0x7d; pmic[0x413] = 0x8e;
        pmic[0x41a] = 0x0a; pmic[0x41d] = 1; pmic[0x49f] = 0x20;
        pmic[0x42e] = 2; pmic[0x42f] = 0x21;
    }
};
static SWINF bus;
static bool plj110_board() { return bus.board; }
static int plj110_arg(const char *k, int fallback) {
    assert(!strcmp(k, "plj110_tcpc_ro") && !fallback); return bus.diagnostic;
}
static int PLJ110PMIFAcquire() {
    assert(!bus.lock);
    if (bus.lockFail) return -1;
    bus.lock = true; ++bus.locks;
    if (bus.lockOverrun) bus.now += 20;
    return 0;
}
static void PLJ110PMIFRelease() {
    assert(bus.lock && !bus.staged && !bus.writeNeedsDelay);
    bus.lock = false; ++bus.unlocks;
}
static void IODelay(unsigned us) {
    if (us == 100) { assert(!bus.lock && bus.adcHeld); ++bus.adcDelay; return; }
    assert(bus.lock);
    if (us == 9) {
        assert(bus.writeNeedsDelay); ++bus.spacing; bus.writeNeedsDelay = false;
    } else { assert(us == 1); ++bus.waits; }
}
static void IOSleep(unsigned ms) {
    assert(!bus.lock && bus.adcHeld);
    bus.now += ms + (bus.adcSlow ? 50 : 0);
    if (!bus.adcStuck && ms == 5) bus.pmic[PLJ110MT6379ADC::Control] = 0;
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
        } else if (reg == PLJ110MT6379ADC::Control || reg == PLJ110MT6379ADC::Select) {
            assert(n == 1 && bus.adcHeld);
            if (reg == PLJ110MT6379ADC::Control) {
                assert(bus.payload == 5 || bus.payload == 11);
                ++bus.adcStarts;
            }
            if (reg != PLJ110MT6379ADC::Control || !bus.adcNotStarted) bus.pmic[reg] = bus.payload;
        } else if (PLJ110MT6379MFD::eventRegister(reg)) {
            assert(n == 1 && bus.payload && (bus.pmic[reg] & bus.payload) == bus.payload);
            bus.pmic[reg] &= (uint8_t)~bus.payload;
            ++bus.eventAcks;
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
        assert((bus.adcHeld && ((n == 1 && (reg == PLJ110MT6379ADC::Control ||
                                            reg == PLJ110MT6379ADC::Select)) ||
                                 (n == 2 && reg == PLJ110MT6379ADC::Report))) ||
               (n == 1 && (reg == 0 || PLJ110MT6379MFD::readable(reg) || reg == 0xdf || reg == 0x78 || reg == 0x121 ||
               reg == 0x41d || reg == 0x41f || reg == 0x49f ||
               reg == 0x491 || reg == 0x492 || (reg >= 0x498 && reg <= 0x49b) ||
               (reg >= 0x4a0 && reg <= 0x4a2))) ||
               (n == 2 && (reg == 0x400 || reg == 0x402 || reg == 0x419 || reg == 0x42e ||
               reg == 0x410 || reg == 0x412 || (reg >= 0x430 && reg <= 0x44e && !(reg & 1)))));
        bus.receive = bus.pmic[reg] | ((unsigned)bus.pmic[reg + 1] << 8) | 0xabcd0000u;
        bus.status = 12;
    }
    if (reg == bus.nack || (write && reg == bus.nackWrite)) bus.status |= 1u << 18;
    if (reg == bus.timeout) bus.status = 2;
}

#include "PLJ110MT6379Route.h"
#include "PLJ110MT6993EINTLayout.h"
#include <utility>
static constexpr int kSuccess = 0;
using DTEntry = const void *;
static PLJ110MT6379Topology topology;
static PLJ110EINTLayout matrix;
static unsigned routeSize;
static int SecureDTLookupEntry(const void *, const char *name, DTEntry *out) {
    assert(!bus.lock && !strcmp(name, "/chosen")); *out = &topology; return 0;
}
static int SecureDTGetProperty(DTEntry chosen, const char *key, const void **v, unsigned *n) {
    assert(!bus.lock && chosen == &topology);
    if (!strcmp(key, PLJ110_EINT_KEY)) {
        *v = &matrix; *n = sizeof(matrix); return 0;
    }
    assert(!strcmp(key, "plj110-mt6379-route"));
    *v = &topology; *n = routeSize; return 0;
}
#include "PLJ110MT6379PMIF.inc"
#include "PLJ110MT6993EINTParent.h"

struct NativeIRQRegisters {
    static unsigned writes;
    static uint32_t read32(const volatile uint32_t *r, unsigned offset) { return r[offset/4]; }
    static uint64_t read64(const volatile uint32_t *r, unsigned offset) {
        return (uint64_t(r[offset/4+1])<<32) | r[offset/4];
    }
    static uint64_t affinity() { return 0; }
    static void writeOne(const volatile uint32_t *r,unsigned offset,uint32_t bit) {
        assert(!bus.lock && bit == 1u<<28);
        ++writes;
        auto *page = const_cast<uint32_t *>(r);
        switch (offset) {
            case 0x0c0: page[0x80/4] |= bit; break;
            case 0x040: page[0] &= ~bit; break;
            case 0x100: page[0x80/4] &= ~bit; break;
            default: assert(false);
        }
    }
};
unsigned NativeIRQRegisters::writes;
using NativeEINT = PLJ110MT6993EINTParent<NativeIRQRegisters>;
#include "test_charge_feedback.h"
static PLJ110ChargeFeedback::Reading published;
static bool slowReport;
static void report(const PLJ110ChargeFeedback::Reading &r) {
    published = r;
    if (slowReport && r.mode != PLJ110ChargePortMode::None) bus.now += 12;
}

using PM = PLJ110MT6379PMIF;
using Key = PM::Key;
using P = PM::Policy;
using R = PM::Sink::Result;
using Access = PM::Access;
struct Fixture {
    PLJ110ChargePortLease port{report};
    uint64_t sequence = 0;
    unsigned damage = badPaths, admissionFault = badPaths;
    PLJ110ChargeFeedback::Frame path(Key k, unsigned transaction = 0) {
        auto f = testPath(k.epoch, k.ticket, ++sequence, bus.now, PLJ110ChargePortMode::PPS, transaction);
        if (targetMA > 3000) f.adapterMA = f.cableMA = f.maxInputMA = targetMA;
        damagePath(f, transaction ? damage : admissionFault);
        return f;
    }
    Key session = {};
    unsigned claims = 0, stops = 0, finishes = 0;
    unsigned targetMA = 500, receiptMA = 500, receiptTX = 1, cableCase = 0;
    bool replay = false, finish = true, fenced = true, reserve = true, delivery = true;
    bool maskChange = false, failedDelivery = false;
    unsigned injectTrip = PLJ110MT6379PowerGuard::Trips;
    bool ccTrip = false;
    unsigned reserved = 0, delivered = 0;
    PLJ110MT6379MFD::Batch batch = {};
    PM::Route route = {414, 4, 2, 0x13080000, 28, 61, 8, 120};
    bool allow = true, preempt = false, clockOverrun = false, fault = false;
    Access deny = Access::Trigger;
    using E = PLJ110MT6993EINT;
    E softDomain;
    bool nativePath;
    PLJ110MT6993GICLease gicHook;
    NativeEINT nativeBoard;
    alignas(8) uint32_t gic[(0x6000+8*446+8)/4] = {};
    const E &domain;
    const E *externalDomain = nullptr;
    const E &liveDomain() const { return externalDomain ? *externalDomain : domain; }
    E::Shot active;
    bool initNative() {
        NativeIRQRegisters::writes = 0;
        NativeEINT::Resources res = {0x6800000,0x40000,gic,0,{}};
        gic[0] = 0x12; gic[1] = 14;
        for (unsigned i = 0; i < PLJ110_EINT_BANKS; ++i) {
            res.banks[i] = banks[i];
            for (unsigned j = 0; j < 3; ++j) regs[i][0x80/4+j] = ~0u;
        }
        regs[2][0x80/4] &= ~(1u<<28);
        return nativeBoard.bind(gicHook,{
            this, [](void *,uint32_t gen) { return gen == 17; },
            [](void *,uint32_t gen) { return gen == 17; },
            [](void *,uint32_t) {},
            [](void *p,const E::Event &e) {
                auto &f = get(p);
                return f.nativeBoard.take(e,e.trigger(),f.active) && f.delegate &&
                       f.delegate(f);
            },
            [](void *,unsigned gpio,unsigned bank,unsigned local) {
                return gpio == 61 && bank == 2 && local == 28;
            },
            [](void *p,const E::Command &c) {
                auto &f = get(p);
                return c.event.gpio==61 && (c.op != E::Operation::Rearm || f.allowRearm);
            },
            [](void *p,uint32_t) { get(p).nativePark(); },
            [](void *p,uint32_t) { return get(p).fenced; }},17,res);
    }
    void nativePark() {
        gic[0x100/4+13] = gic[0x300/4+13] = 0;
    }
    bool nativeIRQ() {
        assert(nativePath);
        gic[0x100/4+13] = gic[0x300/4+13] = 1u<<30;
        regs[2][0] |= 1u<<28;
        const bool ok = gicHook.handle(446);
        gic[0x300/4+13] = 0; // test vector retirement, not a controller write
        return ok;
    }
    bool (*delegate)(Fixture &) = nullptr;
    void *worker = nullptr;
    E::Bank banks[5];
    uint32_t regs[5][1024] = {};
    PM::Notice captured;
    bool domainOpen = true, allowRearm = true;
    unsigned masks = 0, acks = 0, rearms = 0;
    PM parent;
    explicit Fixture(bool readOnly = false, bool native = false)
        : nativePath(native), domain(native ? nativeBoard.domain() : softDomain),
          parent(port, owner()) {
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
                if (!f.softDomain.take(&f, e, e.trigger(), f.active)) return false;
                if (f.delegate) return f.delegate(f);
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
        assert(nativePath ? initNative() : softDomain.bind(source,17,banks));
        port.setUsbPriority(false);
    }
    ~Fixture() {
        if (domainOpen) {
            if (nativePath) { nativePark(); assert(nativeBoard.stop()); }
            else assert(softDomain.stop(this,17));
        }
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
            [](void *p, Key k, const PLJ110MT6379MFD::Batch &b) {
                auto &f = get(p); assert(!bus.lock && k.ticket == f.session.ticket);
                assert(f.liveDomain().lineMatches(17,61,b.shot) && bus.now < b.deadline);
                ++f.reserved; f.batch = b;
                if (f.maskChange) bus.pmic[0x90] ^= 1;
                return f.reserve;
            },
            [](void *p, Key k, const PLJ110MT6379MFD::Batch &b, bool allRetired) {
                auto &f = get(p); assert(!bus.lock && k.ticket == f.session.ticket);
                assert(f.liveDomain().lineMatches(17,61,b.shot) && f.batch.shot == b.shot);
                f.failedDelivery = !allRetired;
                f.batch = b;
                for (unsigned i = 0; i < PLJ110MT6379MFD::Groups; ++i) {
                    const auto g = PLJ110MT6379MFD::group(i);
                    for (unsigned j = 0; j < g.count; ++j)
                        assert(!(bus.pmic[g.events+j] & b.retired[g.first+j]));
                }
                ++f.delivered;
                return f.delivery;
            },
            [](void *p, Key k, uint64_t shot, bool replay) {
                assert(!bus.lock && get(p).batch.shot == shot);
                auto &f = get(p); assert(k.ticket == f.session.ticket);
                ++f.finishes; f.replay = replay; return f.finish;
            },
            [](void *p, Key k) {
                auto &f = get(p);
                return f.externalDomain ? f.session.epoch == k.epoch && f.session.ticket == k.ticket :
                    f.port.owns(PLJ110ChargePortMode::PD, k.epoch, k.ticket);
            },
            [](void *p, Key k, P::Grant &g, PLJ110ChargeFeedback::Frame &path) {
                path = get(p).path(k);
                assert(!bus.lock);
                g = {k.epoch, bus.now, 1000, 5000, get(p).targetMA > 500 ? get(p).targetMA : 500u, 5000, get(p).targetMA,
                     500, 40, 60, true, true, true};
                return true;
            },
            [](void *p, Key k, Access a, const P::Request *r) {
                auto &f = get(p); assert(bus.lock);
                if (a == Access::Trigger || a == Access::Stage) {
                    assert(r && r->epoch == k.epoch && r->ticket == k.ticket);
                    assert(r->mv == 5000 && r->ma == f.targetMA && r->position == 2);
                } else assert(!r);
                if (!f.allow && a == f.deny) return false;
                if (a == Access::Stage && f.ccTrip) bus.pmic[0x4a1] |= 0x40;
                if (a == Access::Stage && f.injectTrip < PLJ110MT6379PowerGuard::Trips) {
                    const auto t = PLJ110MT6379PowerGuard::trip(f.injectTrip);
                    bus.pmic[t.reg] |= t.mask;
                }
                if (a == Access::Trigger) {
                    if (f.preempt) f.port.setUsbPriority(true);
                    if (f.clockOverrun) bus.now += 10;
                    if (f.fault) return false;
                    ++bus.approvals;
                }
                return true;
            },
            [](void *p, Key k, P::PD::Readback &rb, PLJ110ChargeFeedback::Frame &path) {
                path = get(p).path(k, get(p).receiptTX);
                assert(!bus.lock);
                rb = {k.epoch, bus.now, 800, get(p).receiptTX, 2, 5000,
                      get(p).receiptMA, P::PD::PPS, true, true};
                return true;
            },
            [](void *p, Key k, P::End, P::Fence &fence) {
                assert(!bus.lock); ++get(p).stops;
                fence = {k.epoch, k.ticket, bus.now, bus.now + 20, true};
                return get(p).fenced;
            }, &domain, 17,
            [](void *p, Key k, PLJ110MT6379ADC::Channel, uint64_t until) {
                assert(!bus.lock && !bus.adcHeld && get(p).session.ticket == k.ticket && bus.now < until);
                ++bus.adcPins;
                bus.adcHeld = true;
                return true;
            },
            [](void *p, Key k, bool clean) {
                assert(!bus.lock && bus.adcHeld && get(p).session.ticket == k.ticket);
                ++bus.adcFinishes;
                bus.adcHeld = false;
                bus.adcQuiet = clean;
                return true;
            },
            [](void *p, Key key, PLJ110PDCableProof &c) {
                auto &f = get(p);
                assert(bus.lock && key.ticket == f.session.ticket);
                c = {key.epoch,key.ticket,3,bus.now,bus.now+1,
                     0xff008041,3u<<27 | 1u,2u<<5,5,true,true};
                switch (f.cableCase) {
                    case 1: ++c.epoch; break;
                    case 2: ++c.ticket; break;
                    case 3: ++c.cable; break;
                    case 4: c.expires = bus.now; break;
                    case 5: c.sopPrime = false; break;
                    case 6: c.objectCount = 4; break;
                    case 7: c.vdmHeader ^= 0x40; break;
                    case 8: c.cableVDO = 1u<<5; break;
                    case 9: c.identityHeader = 4u<<27 | 1u; break;
                    case 10: c.discoveredThisAttach = false; break;
                    case 11: return false;
                }
                return true;
            }};
    }
    R start() { return parent.attach(1, bus.now, bus.now + 10); }
    PM::Notice edge() {
        regs[2][0] |= 1u << 28;
        assert(softDomain.dispatch(this,17,446));
        PM::Notice bad;
        assert(!parent.capture(this,session,active,bus.now,bus.now+5,bad));
        return captured;
    }
    R service(const PM::Notice &notice) {
        R r = parent.service(notice);
        if (r == R::Pending || r == R::Fixed || r == R::PPS)
            assert(softDomain.rearm(this,active));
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
        if (targetMA > 3000) b[8] = uint8_t(targetMA/50);
        return inject(b, sizeof(b));
    }
};
static void handshake() {
    Fixture f;
    bus.pmic[0x6a] = 0; // MFD thread cleared this before the PD child
    assert(f.start() == R::Pending && bus.commands == 30 && bus.retired == 30);
    assert(f.source() == R::Pending && bus.triggers == 1 && bus.clearMask == 4);
    const uint8_t expected[] = {0x20, 6, 0x82, 0x10, 0x0a, 0xf4, 1, 0x20};
    assert(!memcmp(bus.pmic + 0x450, expected, sizeof(expected)));
    uint8_t accept[] = {3, 0, 0xa3, 3};
    uint8_t ready[] = {3, 0, 0xa6, 5};
    assert(f.inject(accept, sizeof(accept), true) == R::Pending && bus.clearMask == 0x44);
    assert(f.inject(ready, sizeof(ready)) == R::PPS && bus.clearMask == 4);
    assert(published.mode == PLJ110ChargePortMode::PPS && published.valid(bus.now));
    assert(published.microwatts() == 1767900 && published.microwatts() != 5000 * 500);
    assert(f.finishes == 3 && !f.replay && bus.retired == bus.commands - bus.writes);
    assert(bus.writes == 8 && !f.parent.quarantined());
    assert(f.masks == 3 && f.acks == 3 && f.rearms == 3);
    ++bus.now;
    f.targetMA = 450;
    bus.pmic[0x41d] = 3; // negotiated, source grants SinkTxOK before a new AMS
    Key stale = {f.session.epoch, f.session.ticket + 1};
    assert(f.parent.detach(stale) == R::Pending && !f.stops);
    assert(f.parent.retune(stale) == R::Pending && bus.triggers == 1);
    assert(f.parent.retune(f.session) == R::Pending && bus.triggers == 2);
    assert(!published.valid(bus.now)); // retune pending, previous reading withdrawn
    const uint8_t adjusted[] = {0x20, 6, 0x82, 0x12, 0x09, 0xf4, 1, 0x20};
    assert(!memcmp(bus.pmic + 0x450, adjusted, sizeof(adjusted)));
    accept[3] = 7; ready[3] = 9;
    assert(f.inject(accept, sizeof(accept), true) == R::Pending);
    f.receiptMA = 450; f.receiptTX = 2;
    assert(f.inject(ready, sizeof(ready)) == R::PPS);
    bus.now = 45;
    assert(f.parent.tick() == R::Pending && bus.triggers == 3);
    accept[3] = 11; ready[3] = 13;
    assert(f.inject(accept, sizeof(accept), true) == R::Pending);
    f.receiptTX = 3;
    assert(f.inject(ready, sizeof(ready)) == R::PPS && f.parent.nextWakeMS() == 85);
    assert(published.valid(bus.now) && f.parent.cancel() == R::Off);
    assert(!published.valid(bus.now));
}
static void newAMS() {
    for (unsigned kind = 0; kind < 2; ++kind) {
        Fixture f;
        assert(f.start() == R::Pending && f.source() == R::Pending);
        uint8_t accept[] = {3,0,0xa3,3}, ready[] = {3,0,0xa6,5};
        assert(f.inject(accept, sizeof(accept), true) == R::Pending);
        assert(f.inject(ready, sizeof(ready)) == R::PPS);
        bus.pmic[0x41d] = 2; // Rp 1.5: old contract remains, new AMS prohibited
        if (kind) {
            bus.now = f.parent.nextWakeMS();
            assert(f.parent.tick() == R::Off);
        } else {
            ++bus.now; f.targetMA = 450;
            assert(f.parent.retune(f.session) == R::Off);
        }
        assert(!f.port.busy() && bus.triggers == 1 && f.stops == 1);
    }
}

static void protection() {
    // A currently safe rail does not imply that the *next* RDO fits it.
    for (unsigned i = 0; i < 4; ++i) {
        PLJ110ChargeFeedback guard;
        auto f = testPath(1, 2, 1, 5, PLJ110ChargePortMode::PPS);
        if (i == 0) f.minInputMV = 4980;
        if (i == 1) f.maxInputMV = 4990;
        if (i == 2) f.adapterMA = 450;
        if (i == 3) f.cableMA = 450;
        assert(guard.observe(f, 1, 2, 5, true));
        assert(!guard.allows(i == 0 ? 4960 : 5000, 500));
    }
    for (unsigned i = 0; i < 22; ++i) {
        Fixture f;
        assert(f.start() == R::Pending);
        f.admissionFault = i;
        assert(f.source() == R::Off && f.stops == 1);
        assert(!published.valid(bus.now) && !f.port.busy() && !bus.triggers);
    }
    {
        Fixture f;
        assert(f.start() == R::Pending && f.source() == R::Pending);
        uint8_t accept[] = {3, 0, 0xa3, 3};
        uint8_t ready[] = {3, 0, 0xa6, 5};
        assert(f.inject(accept, sizeof(accept), true) == R::Pending);
        slowReport = true;
        assert(f.inject(ready, sizeof(ready)) == R::Off && !published.valid(bus.now));
        slowReport = false;
    }
    for (unsigned i = 0; i < badPaths; ++i) {
        Fixture f;
        assert(f.start() == R::Pending && f.source() == R::Pending);
        uint8_t accept[] = {3, 0, 0xa3, 3};
        uint8_t ready[] = {3, 0, 0xa6, 5};
        assert(f.inject(accept, sizeof(accept), true) == R::Pending);
        f.damage = i;
        assert(f.inject(ready, sizeof(ready)) == R::Off && f.stops == 1);
        assert(!published.valid(bus.now) && !f.port.busy() && bus.triggers == 1);
    }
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
                     Access::Stage, Access::Trigger, Access::Interrupt, Access::Receiver, Access::Charger}) {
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
        assert(f.softDomain.rearm(&f,f.active)); // faulty provider: rearmed too early
        assert(f.parent.service(n) == R::Off && bus.commands == before && !bus.writes);
    }
    {
        Fixture f; assert(f.start() == R::Pending);
        assert(f.parent.service(f.edge()) == R::Pending);
        unsigned before = bus.commands;
        f.allowRearm = false;
        assert(!f.softDomain.rearm(&f,f.active));
        assert(!f.domain.lineMatches(17,61,0) && f.domain.lineMatches(17,38,0));
        assert(!f.domain.lineMatches(17,61,UINT64_MAX));
        assert(f.parent.tick() == R::Off && bus.commands == before && !bus.writes);
    }
    for (int i=0; i<2; ++i) {
        Fixture f;
        if (i) assert(f.start() == R::Pending);
        assert(f.softDomain.stop(&f,17)); f.domainOpen = false;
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
        assert(!f.softDomain.dispatch(&f,17,446));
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
        assert(bus.commands == before + 6 && !bus.writes && bus.pmic[0x6a] == 1);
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
static void adc() {
    using ADC = PLJ110MT6379ADC;
    for (unsigned fault = 0; fault <= 7; ++fault) {
        Fixture f;
        ADC::Sample sample;
        assert(f.start() == R::Pending);
        assert(!f.parent.sampleADC(f.session, ADC::Channel::PDVBUS, 20, sample));
        assert(f.source() == R::Pending);
        uint8_t accept[] = {3, 0, 0xa3, 3};
        uint8_t ready[] = {3, 0, 0xa6, 5};
        assert(f.inject(accept, sizeof(accept), true) == R::Pending);
        assert(f.inject(ready, sizeof(ready)) == R::PPS);
        const auto before = bus.now;
        bus.pmic[ADC::Select] = 0x83;
        bus.pmic[ADC::Report] = 0x13;
        bus.pmic[ADC::Report+1] = 0x74;
        unsigned lifetime = 20;
        switch (fault) {
            case 1: bus.adcStuck = true; break;
            case 2: f.allow = false; f.deny = Access::ADCWrite; break;
            case 3: bus.adcSlow = true; break;
            case 4: bus.pmic[ADC::Control] = 4; break; // somebody else's conversion
            case 5: lifetime = 5; break;
            case 6: bus.nack = ADC::Report; break;
            case 7: bus.adcNotStarted = true; break;
        }
        assert(f.parent.sampleADC(f.session, ADC::Channel::PDVBUS, bus.now+lifetime, sample) ==
               (fault == 0));
        assert(bus.adcPins == (fault == 5 ? 0u : 1u) &&
               bus.adcPins == bus.adcFinishes && !bus.adcHeld);
        if (!fault) {
            assert(sample.milli == 4980 && sample.began == before && sample.observed == before+6);
            assert(sample.channel == ADC::Channel::PDVBUS && sample.ticket == f.session.ticket);
            assert(bus.pmic[ADC::Select] == 0x83 && bus.adcQuiet && bus.adcStarts == 1);
            assert(bus.triggers == 1 && f.parent.cancel() == R::Off);
        } else assert(!sample.ticket && !sample.milli);
        if (fault == 1) assert(bus.adcDelay == 10);
        if (fault == 1 || fault == 2 || fault == 3 || fault == 6 || fault == 7)
            assert(!bus.adcQuiet && f.stops == 1 && !published.valid(bus.now));
        if (fault == 4 || fault == 5) assert(bus.adcQuiet && !bus.adcStarts && !f.stops);
    }
}

static void highCurrentCable() {
    // Synthetic APDO and marker words exercise admission only, host-only.
    for (unsigned i=0;i<=11;++i) {
        Fixture f;
        f.targetMA = 3500;
        f.cableCase = i;
        assert(f.start() == R::Pending);
        assert(f.source() == (i ? R::Off : R::Pending));
        assert(bus.triggers == (i ? 0u : 1u));
    }
}

static void interlocks() {
    {
        Fixture f;
        assert(f.start() == R::Pending);
        f.ccTrip = true;
        assert(f.source() == R::Off && !bus.triggers && f.stops == 1);
        assert(bus.pmic[0x4a1] & 0x40); // no fault acknowledgement by this leaf
    }
    for (const auto p : {std::pair<unsigned,uint8_t>{0x491,0},{0x492,0},{0x498,4},
                         {0x499,0x20},{0x49a,0x40},{0x49b,0x80},{0x4a0,1},
                         {0x4a1,0x80},{0x4a2,0x20}}) {
        Fixture f;
        bus.pmic[p.first] = p.second;
        assert(f.start() == R::Off && !bus.writes && !bus.triggers);
    }
    for (unsigned i = 0; i < PLJ110MT6379PowerGuard::Trips; ++i) {
        // Masked/pre-existing at attach or arriving late after TX staging.
        for (unsigned phase = 0; phase < 3; ++phase) {
            Fixture f;
            const auto trip = PLJ110MT6379PowerGuard::trip(i);
            if (phase == 0) {
                bus.pmic[trip.reg] = trip.mask;
                assert(f.start() == R::Off);
            } else {
                assert(f.start() == R::Pending);
                if (phase == 1) {
                    // Deliver a genuine MFD safety event before TX. The
                    // sibling consumes it; that cannot undo the trip.
                    bus.pmic[trip.reg] = trip.mask;
                    for (unsigned g = 0; g < PLJ110MT6379MFD::Groups; ++g) {
                        auto x = PLJ110MT6379MFD::group(g);
                        if (trip.reg >= x.events && trip.reg < unsigned(x.events)+x.count)
                            bus.pmic[0x0b] |= x.indicator;
                    }
                } else f.injectTrip = i;
                assert(f.source() == R::Off);
            }
            assert(!bus.triggers && f.stops == 1 && !f.port.busy());
            if (phase == 1) assert(f.delivered == 1 && (bus.pmic[trip.reg] & trip.mask) == 0);
            else assert(bus.pmic[trip.reg] & trip.mask);
        }
    }
    for (unsigned state : {8u,9u,15u}) {
        Fixture f;
        bus.pmic[0x121] = state;
        assert(f.start() == R::Off && !bus.writes && !bus.triggers);
    }
    Fixture unplugged;
    bus.pmic[0x78] = 0;
    assert(unplugged.start() == R::Off && !bus.triggers);
}

static void mfd() {
    for (unsigned fault = 0; fault <= 9; ++fault) {
        Fixture f;
        assert(f.start() == R::Pending);
        bus.pmic[0x0b] = 0xff; // every group plus dummy UFCS
        uint8_t left[16] = {};
        for (unsigned i = 0; i < PLJ110MT6379MFD::Groups; ++i) {
            const auto g = PLJ110MT6379MFD::group(i);
            for (unsigned j = 0; j < g.count; ++j) {
                unsigned safe = 255;
                for (unsigned k = 0; k < PLJ110MT6379PowerGuard::Trips; ++k) {
                    const auto t = PLJ110MT6379PowerGuard::trip(k);
                    if (t.reg == g.events+j) safe &= ~t.mask;
                }
                const unsigned first = safe & -safe, rest = safe & ~first;
                const unsigned extra = rest & -rest;
                bus.pmic[g.mask+j] = 0xff & ~first;
                bus.pmic[g.events+j] = first | extra;
                left[g.first+j] = extra;
            }
        }
        switch (fault) {
            case 1: f.reserve = false; break;
            case 2: f.maskChange = true; break;
            case 3: f.allow = false; f.deny = Access::RetireMFD; break;
            case 4: f.delivery = false; break;
            case 5: bus.pmic[0xaa] = 0xff; break;
            case 6: bus.pmic[0xaa] = 0xfc; break; // unknown live pd_evt bit
            case 7: bus.nack = 0x50; break;
            case 8: bus.pmic[0x0b] = 0xfe; break;
            case 9:
                // Initial capture reads fine. The W1C is issued but NACK
                // makes its effect uncertain; retain the pre-reserved batch.
                f.maskChange = false;
                bus.pmic[0x69] = 0;
                bus.nackWrite = 0x60;
                break;
        }
        const bool ok = fault == 0 || fault == 8;
        assert(f.source() == (ok ? R::Pending : R::Off));
        assert(bus.triggers == (ok ? 1u : 0u));
        assert(bus.eventAcks == ((ok || fault == 4) ? 16u : fault == 9 ? 10u : 0u));
        if (fault == 9) {
            assert(f.failedDelivery && f.delivered == 1 && f.batch.retired[0] == 1);
            assert(f.batch.retired[9] == 0 && f.batch.attempted[9] == 1 && f.parent.quarantined());
        }
        if (fault == 7) assert(f.parent.quarantined());
        if (ok) {
            assert(f.batch.eusb() && f.batch.shot == f.active.serial());
            assert(f.batch.hardChild(120) && f.batch.hardChild(127) &&
                   f.batch.hardChild(104) && !f.batch.hardChild(126));
            assert(f.reserved == 1 && f.delivered == 1);
            for (unsigned i = 0; i < PLJ110MT6379MFD::Groups; ++i) {
                const auto g = PLJ110MT6379MFD::group(i);
                for (unsigned j = 0; j < g.count; ++j) assert(bus.pmic[g.events+j] == left[g.first+j]);
            }
        }
    }
    // An MFD-only wake still reaches the ADC child, without TCPC writes,
    // request or synthetic proof of power.
    Fixture f;
    assert(f.start() == R::Pending);
    bus.pmic[0x0b] = 0x10; bus.pmic[0x59] = 1;
    assert(f.service(f.edge()) == R::Pending && f.delivered == 1 &&
           bus.eventAcks == 1 && !bus.triggers && !f.finishes);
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
        assert(f.softDomain.rearm(&f,f.active)); // owner retired the cancelled work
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
#include "test_charge_worker.inc"

int main() {
    worker();
    nativeBinding();
    receiver();
    interrupts();
    mfd();
    interlocks();
    highCurrentCable();
    adc();
    handshake();
    protection();
    newAMS();
    gate();
    denial();
    busErrors();
    std::puts("MT6993 SWINF2 -> MT6379 regmap -> TCPCI -> PD policy: OK");
}
