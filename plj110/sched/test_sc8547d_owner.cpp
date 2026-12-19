#include <cstdint>
#include <cstring>
#include <utility>
#include "PLJ110MT6993EINTLayout.h"
#include "PLJ110MT6379Route.h"
static PLJ110SC8547DTopology topology = {1,0x13950000,0x12970000,400000,0x6a,38,37,7};
static unsigned topologySize = sizeof(topology);
static PLJ110EINTLayout matrix;
using DTEntry = const void *;
static constexpr int kSuccess = 0;
static bool plj110_board() { return true; }
static int SecureDTLookupEntry(const void *, const char *name, DTEntry *out) {
    if (strcmp(name, "/chosen")) return -1;
    *out = &matrix;
    return 0;
}
static int SecureDTGetProperty(DTEntry e, const char *key, const void **bytes, unsigned *size) {
    if (e != &matrix) return -1;
    if (!strcmp(key, PLJ110_SC8547D_ROUTE_KEY)) {
        *bytes = &topology;
        *size = topologySize;
        return 0;
    }
    if (strcmp(key, PLJ110_EINT_KEY)) return -1;
    *bytes = e;
    *size = sizeof(matrix);
    return 0;
}
#include "PLJ110SC8547DOwner.h"
#include "test_charge_feedback.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using A = PLJ110SC8547DOwner;
using M = A::Mode;
using F = A::Phase;
using R = A::Reason;

struct Fixture {
    PLJ110ChargePortLease port;
    A::Snapshot frame = {};
    uint8_t id = 0x49, ctrl = 0, pump = 0;
    bool locked = false, torn = false, wrongKey = false, stopOK = true, irqOK = true;
    int requestStatus = 0, badReg = -1;
    unsigned reads = 0, captures = 0, finishes = 0, submits = 0, stops = 0;
    unsigned voocIRQs = 0, ufcsIRQs = 0;
    unsigned damage = badPaths;
    A::CPA requested = A::Invalid;
    uint64_t ms = 10, captureDelay = 0, finishDelay = 0, irqDelay = 0;
    uint64_t at(uint64_t now) { if (ms < now) ms = now; return now; }
    A adapter;

    Fixture() : adapter(port, ops()) {
        port.setUsbPriority(false);
        reset(9);
    }
    void reset(uint64_t at) {
        this->at(at);
        const uint64_t sequence = frame.sequence;
        frame = {};
        frame.sequence = sequence;
        frame.observed = at;
        frame.expires = at + 100;
        frame.plj110 = frame.selectedMain = frame.exclusive = frame.attachedSink = true;
        frame.usbIdle = frame.cpaPermitted = frame.protectionOK = frame.thermalOK = true;
        frame.routeVerified = true;
        frame.cpaAllow = A::Invalid;
        frame.dpdm = A::AP;
        pump = ctrl = 0;
    }
    A::Provider ops() {
        return {this,
            [](void *p, const A::Key &key, A::Snapshot &f) {
                auto &b = *static_cast<Fixture *>(p);
                assert(!b.locked && b.port.owns(key.mode, key.epoch, key.ticket));
                b.locked = true;
                ++b.captures;
                b.ms += b.captureDelay;
                ++b.frame.sequence;
                f = b.frame;
                f.key = key;
                f.feedback = testPath(key.epoch,key.ticket,f.sequence,f.observed,key.mode);
                damagePath(f.feedback, b.damage);
                if (b.wrongKey) --f.key.ticket;
                return true;
            },
            [](void *p, const A::Key &key, uint64_t seq, uint8_t bus, uint8_t address,
               uint8_t reg, uint8_t &out) {
                auto &b = *static_cast<Fixture *>(p);
                assert(b.locked && seq == b.frame.sequence);
                assert(b.port.owns(key.mode, key.epoch, key.ticket));
                assert(bus == 1 && address == 0x6a);
                ++b.reads;
                if (reg == 0x36) out = b.id;
                else if (reg == 0x2b) out = b.ctrl;
                else { assert(reg == 0x07); out = b.pump; }
                return b.badReg == reg ? 0 : 1;
            },
            [](void *p, const A::Key &, uint64_t seq) {
                auto &b = *static_cast<Fixture *>(p);
                assert(b.locked && seq == b.frame.sequence);
                b.locked = false;
                ++b.finishes;
                b.ms += b.finishDelay;
                return !b.torn;
            },
            [](void *p, const A::Key &k, uint64_t permit, A::CPA type) {
                auto &b = *static_cast<Fixture *>(p);
                assert(!b.locked && !b.port.usbPriority() && permit == b.frame.sequence);
                assert(b.port.owns(k.mode, k.epoch, k.ticket));
                assert(type == (k.mode == M::SuperVOOC ? 3 : 4));
                ++b.submits;
                b.requested = type;
                b.frame.cpaPending |= 1u << type; // may precede native -EBUSY
                return b.requestStatus;
            },
            [](void *p, const A::Key &k, A::CPA type) {
                auto &b = *static_cast<Fixture *>(p);
                assert(!b.locked && type == b.requested);
                assert(b.port.owns(k.mode, k.epoch, k.ticket));
                ++b.stops;
                return b.stopOK;
            },
            [](void *p, const A::IRQ &e) {
                auto &b = *static_cast<Fixture *>(p);
                assert(!b.locked && e.key.mode == M::SuperVOOC && e.gpio == 38);
                ++b.voocIRQs;
                b.ms += b.irqDelay;
                return b.irqOK;
            },
            [](void *p, const A::IRQ &e) {
                auto &b = *static_cast<Fixture *>(p);
                assert(!b.locked && e.key.mode == M::UFCS && e.gpio == 38);
                ++b.ufcsIRQs;
                b.ms += b.irqDelay;
                return b.irqOK;
            },
            [](void *p) { return static_cast<Fixture *>(p)->ms; }};
    }
    bool begin(M mode) { return adapter.begin(mode, 4, 10, 40, 4); }
    void service(uint64_t now) { frame.observed = now; adapter.service(at(now)); }
    A::IRQ event(uint64_t seq, uint64_t now) {
        at(now);
        const bool v = requested == A::VOOC;
        return {adapter.key(), seq, now, now + 2, 38, v, !v};
    }
    void routed() {
        frame.cpaPending = 0;
        frame.cpaAllow = requested;
        if (requested == A::VOOC) {
            frame.voocphyEnabled = true;
            frame.dpdm = A::ToVOOC;
            ctrl = 0x80;
            frame.voocOnline = frame.voocStarted = true;
            frame.voocSID = 0x11000013;
        } else {
            frame.ufcsEnabled = frame.ufcsPhyActive = true;
            frame.dpdm = A::ToUFCS;
            frame.ufcsOnline = true;
            frame.handshake = A::Success;
        }
    }
    void charge() {
        routed();
        frame.voocCharging = requested == A::VOOC;
        frame.ufcsCharging = requested == A::UFCS;
        frame.handshake = A::Idle;
        frame.ufcsHandshakeSuccess = requested == A::UFCS;
        frame.adapterOK = frame.cableOK = frame.authOK = true;
        frame.pumpsOK = frame.powerConfirmed = true;
        pump = 0x80;
    }
};

static void handoff(M mode) {
    Fixture b;
    assert(b.begin(mode) && b.submits == 1 && b.reads == 3);
    b.service(11); // native return 0 and a pending bit do not prove selection
    b.routed();
    b.frame.observed = 12;
    assert(b.adapter.interrupt(&b, 12, b.event(1, 12)));
    assert(b.adapter.phase() == F::Waiting && b.adapter.activeMode(12) == M::None);
    b.charge();
    b.frame.observed = 13;
    assert(b.adapter.interrupt(&b, 13, b.event(2, 13)));
    assert(b.adapter.activeMode(13) == mode);
    assert(b.voocIRQs == (mode == M::SuperVOOC ? 2u : 0u));
    assert(b.ufcsIRQs == (mode == M::UFCS ? 2u : 0u));
    b.port.setUsbPriority(true);
    b.port.setUsbPriority(false);
    assert(!b.adapter.interrupt(&b, 14, b.event(3, 14)));
    assert(b.voocIRQs + b.ufcsIRQs == 2 && b.stops == 1 && b.port.busy());
    b.reset(15);
    b.frame.stopConfirmed = b.frame.workDrained = true;
    b.frame.routeVerified = false; // AP cache alone is insufficient
    b.service(15);
    b.frame.routeVerified = true;
    b.pump = 0x80;
    b.service(18);
    assert(b.adapter.phase() == F::Quarantined && b.port.busy());
    b.pump = 0;
    b.service(19);
    assert(!b.port.busy() && b.port.acquire(M::PD, 4));
    assert(b.captures == b.finishes && !b.locked);
}

static void preflight() {
    Fixture missing;
    auto ops = missing.ops();
    ops.stopAndRestore = nullptr;
    A unbound(missing.port, ops);
    assert(!unbound.begin(M::UFCS, 4, 10, 40, 4));
    assert(unbound.reason() == R::Unbound && !missing.reads);
    for (int i = 0; i < 21; ++i) {
        Fixture b;
        auto &s = b.frame;
        switch (i) {
            case 0: s.plj110 = false; break;
            case 1: s.selectedMain = false; break;
            case 2: s.exclusive = false; break;
            case 3: b.wrongKey = true; break;
            case 4: s.expires = 10; break;
            case 5: s.observed = 11; break;
            case 6: s.usbIdle = false; break;
            case 7: s.cpaPermitted = false; break;
            case 8: s.attachedSink = false; break;
            case 9: s.thermalOK = false; break;
            case 10: s.fault = true; break;
            case 11: b.id = 0x48; break;
            case 12: b.badReg = 0x36; break;
            case 13: b.badReg = 0x2b; break;
            case 14: b.badReg = 0x07; break;
            case 15: b.torn = true; break;
            case 16: s.cpaAllow = A::BC12; break;
            case 17: s.cpaAllow = 2; break; // PPS owner
            case 18: s.cpaPending = 1u << A::VOOC; break;
            case 19: b.pump = 0x80; break;
            case 20: s.dpdm = A::ToUFCS; break;
        }
        assert(!b.begin(M::UFCS) && !b.submits && !b.port.busy());
        if (i <= 10) assert(!b.reads);
        if (i == 11 || i == 12) assert(b.reads == 1);
        assert(b.captures == b.finishes && !b.locked);
    }
    Fixture busy;
    busy.frame.cpaAllow = A::BC12;
    busy.frame.bc12Finished = true;
    busy.requestStatus = -16;
    busy.stopOK = false;
    assert(!busy.begin(M::SuperVOOC) && busy.stops == 1);
    assert(busy.adapter.phase() == F::Quarantined && busy.port.busy());
    busy.frame.stopConfirmed = busy.frame.workDrained = true;
    busy.service(11); // pending bit left by unsuccessful identification
    assert(busy.port.busy() && busy.submits == 1);
    busy.frame.cpaPending = 0;
    busy.service(12);
    assert(!busy.port.busy());
}

static void evidence(M mode) {
    for (int i = 0; i < 18; ++i) {
        Fixture b;
        assert(b.begin(mode));
        b.charge();
        auto &s = b.frame;
        switch (i) {
            case 0: s.cableOK = false; break;
            case 1: s.authOK = false; break;
            case 2: s.adapterOK = false; break;
            case 3: s.pumpsOK = false; break;
            case 4: s.powerConfirmed = false; break;
            case 5: b.pump = 0; break;
            case 6: s.ufcsEnabled = s.voocphyEnabled = true; break;
            case 7: s.routeVerified = false; break;
            case 8: s.protectionOK = false; break;
            case 9: s.thermalOK = false; break;
            case 10: s.cpaAllow = A::Invalid; break;
            case 11: s.dpdm = A::AP; break;
            case 12: s.voocCharging = s.ufcsCharging = true; break;
            case 13: s.voocOnline = s.ufcsOnline = false; break;
            case 14: s.voocSID = 0x11000012; s.handshake = A::Waiting; break;
            case 15: s.voocNormalPath = true; s.handshake = A::Failed; break;
            case 16: s.voocStarted = false; s.ufcsTestMode = true; break;
            case 17: b.ctrl ^= 0x80; break;
        }
        b.service(11);
        assert(b.stops == 1 && b.adapter.phase() == F::Stopping);
        assert(b.adapter.activeMode(11) == M::None);
    }
}

static void ufcsHandshake() {
    for (int i = 0; i < 4; ++i) {
        Fixture b;
        assert(b.begin(M::UFCS));
        b.charge();
        if (i == 0) b.frame.handshake = A::Success; // unconsumed hardware success
        if (i == 1) b.frame.ufcsHandshakeSuccess = false; // no PING result
        if (i == 2) {
            b.frame.handshake = A::Success;
            b.frame.ufcsHandshakeSuccess = false;
        }
        if (i == 3) {
            b.service(11);
            assert(b.adapter.activeMode(11) == M::UFCS);
            b.frame.ufcsHandshakeSuccess = false; // native reset after admission
        }
        b.service(12);
        assert(b.adapter.activeMode(12) == M::None && b.stops == 1);
        b.reset(13);
        b.frame.stopConfirmed = b.frame.workDrained = true;
        b.frame.ufcsHandshakeSuccess = true;
        b.service(13);
        assert(b.port.busy());
        b.frame.ufcsHandshakeSuccess = false;
        b.service(14);
        assert(!b.port.busy());
    }
}

static void irqFailures() {
    for (int i = 0; i < 9; ++i) {
        Fixture b;
        assert(b.begin(M::UFCS));
        b.routed();
        b.frame.observed = 11;
        auto e = b.event(1, 11);
        switch (i) {
            case 0: ++e.key.ticket; break;
            case 1: e.gpio = 37; break; // slave
            case 2: e.sequence = 2; break;
            case 3: e.voocphyEnabled = true; break;
            case 4: e.expires = 11; break;
            case 5: b.irqOK = false; break;
            case 6: e.observed = 9; break;
            case 7: assert(b.adapter.interrupt(&b, 11, e)); break;
            case 8: e.observed = 12; break;
        }
        assert(!b.adapter.interrupt(&b, 11, e));
        assert(b.stops == (i == 0 ? 0u : 1u));
        assert(b.ufcsIRQs == (i == 5 || i == 7 ? 1u : 0u) && !b.voocIRQs);
    }
}

#include "test_mt6993_i2c1.inc"
#include "test_sc8547d_eint.inc"

static void boardTiming() {
    Fixture missing;
    auto ops = missing.ops();
    ops.clockMS = nullptr;
    A unbound(missing.port, ops);
    assert(!unbound.begin(M::UFCS, 4, 10, 40, 4) && !missing.captures);
    assert(unbound.reason() == R::Unbound);

    Fixture slow;
    slow.captureDelay = 30;
    assert(!slow.begin(M::SuperVOOC) && !slow.submits && !slow.reads);
    assert(slow.captures == 1 && slow.finishes == 1 && !slow.locked);

    for (M mode : {M::SuperVOOC, M::UFCS}) {
        Fifo f;
        auto &b = f.b;
        assert(f.adapter.begin(mode, 4, 10, 40, 4) && f.adapter.nextDeadlineMS() == 40);
        b.charge();
        b.frame.observed = 11;
        b.frame.expires = 13;
        b.finishDelay = 2;
        f.adapter.service(b.at(11));
        assert(f.adapter.activeMode(13) == M::None && f.adapter.phase() == F::Stopping);
        assert(b.stops == 1 && b.port.busy() && f.pins == 2 && f.releases == 2);
        assert(!b.locked && !f.pinned && f.adapter.nextDeadlineMS() == 17);
        b.reset(14);
        b.frame.stopConfirmed = b.frame.workDrained = true;
        b.frame.expires = 16;
        f.adapter.service(14);
        assert(b.port.busy() && f.releases == 3); // returned an expired terminal sample
        b.finishDelay = 0;
        b.frame.expires = 30;
        b.frame.observed = 17;
        f.adapter.service(b.at(17));
        assert(!b.port.busy() && b.stops == 1 && f.pins == f.releases);

        const A::EINTRoute route = {414, 4, 0, 0x12080000, 29, 38, 2, true};
        for (unsigned i = 0; i < 3; ++i) {
            Fifo q;
            auto &owner = q.b;
            IRQDomain irq;
            A a(owner.port, q.native(), q.bus, route, irq.domain, 17);
            assert(a.begin(mode, 4, 10, 40, 4));
            owner.charge();
            owner.frame.observed = 11;
            A::Edge e = {mode == M::SuperVOOC, mode == M::UFCS, 11, 13};
            assert(irq.fire(a, owner, e));
            if (i == 0) owner.at(13); // expired before worker dispatch
            if (i == 1) owner.irqDelay = 2; // consumed but too late to sample
            if (i == 2) owner.finishDelay = 2; // too late to rearm
            assert(!a.service(irq.n, owner.at(11)) && owner.stops == 1 && owner.port.busy());
            assert(owner.voocIRQs + owner.ufcsIRQs == (i == 0 ? 0u : 1u));
            assert(q.pins == (i == 2 ? 2u : 1u) && q.pins == q.releases);
            assert(owner.captures == owner.finishes && !owner.locked);
            assert(a.phase() == F::Stopping && !a.service(irq.n, owner.at(13)));
        }
    }
}

int main() {
    boardTiming();
    mt6993I2C1();
    sc8547dEINT();
    preflight();
    irqFailures();
    ufcsHandshake();
    for (M mode : {M::SuperVOOC, M::UFCS}) { handoff(mode); evidence(mode); }
    std::puts("SC8547D master preflight, CPA, IRQ, protected charging and drain: OK");
}
