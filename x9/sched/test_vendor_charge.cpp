#include "test_vendor_owner.h"
#include <cstdio>
#include <initializer_list>

static void arbitration() {
    X9ChargePortLease port;
    S unbound(port);
    assert(!unbound.begin(M::UFCS, 1, 1, 2, 1) && unbound.reason() == R::Unbound);
    assert(!port.acquire(M::PD, 2)); // unknown USB state
    port.setUsbPriority(false);
    assert(!port.acquire(M::None, 2) && !port.acquire(static_cast<M>(201), 2));
    assert(!port.acquire(M::PD, 0));
    Board b;
    for (M pd : {M::PD, M::PPS}) {
        auto token = b.port.acquire(pd, 2);
        assert(token && !b.port.release(pd, 2, 0) && !b.port.release(pd, 1, token));
        assert(!b.begin(M::SuperVOOC) && !b.begin(M::UFCS) && b.reads == 0);
        assert(!b.port.release(M::UFCS, 2, token));
        assert(b.port.release(pd, 2, token));
        assert(!b.port.acquire(M::UFCS, 1));
    }
    assert(!b.begin(M::PD) && !b.begin(M::PPS) && !b.begin(M::UFCS, 0));
    assert(!b.session.begin(M::UFCS, 2, 10, 10, 5));
    assert(!b.session.begin(M::UFCS, 2, 10, 30, 0));
    b.port.setUsbPriority(true);
    assert(!b.begin(M::UFCS) && !b.reads);
}

static void cycle(M mode) {
    Board b;
    const M other = mode == M::UFCS ? M::SuperVOOC : M::UFCS;
    assert(b.begin(mode) && !b.begin(other) && b.requests == 1);
    const auto k = b.session.key();
    assert(!b.port.acquire(M::PPS, 2) && !b.port.acquire(other, 2));
    b.service(11);
    b.s.cpa = mode == M::UFCS ? P::UFCS : P::VOOC;
    b.service(12);
    b.paths(b.s.cpa);
    b.service(13);
    assert(b.session.phase() == F::Waiting && b.session.activeMode(13) == M::None);
    b.charging(mode);
    b.service(14);
    b.service(31); // handshake deadline does not cap a confirmed session
    assert(b.session.activeMode(31) == mode && b.session.activeMode(110) == M::None);
    b.session.cancel(k, 32);
    b.session.cancel(k, 32);
    assert(b.stops == 1 && b.session.activeMode(32) == M::None && b.port.busy());
    b.ended(33);
    assert(!b.port.busy() && b.session.phase() == F::Idle);
    b.reset(34);
    assert(b.begin(other, 2, 34) && b.session.key().ticket != k.ticket);
    b.session.cancel(k, 35, R::Detached);
    assert(b.stops == 1 && b.session.phase() == F::Waiting);
    b.session.cancel(b.session.key(), 36, R::Detached);
    b.ended(37);
    assert(b.stops == 2 && !b.port.busy() && b.session.reason() == R::Detached);
    assert(b.port.acquire(M::PD, 3));
}

static void rejection() {
    for (unsigned i = 0; i < 10; ++i) {
        Board b;
        switch (i) {
            case 0: b.readOK = false; break;
            case 1: b.s.protectionOK = false; break;
            case 2: b.s.attachedSink = false; break;
            case 3: b.s.usbIdle = false; break;
            case 4: b.s.exclusive = false; break;
            case 5: b.s.irq = P::UFCS; break;
            case 6: b.s.fault = true; break;
            case 7: b.s.expires = 10; break;
            case 8: b.s.stage = T::Denied; break;
            case 9: b.s.powerConfirmed = true; break;
        }
        assert(!b.begin(M::SuperVOOC) && !b.requests && !b.stops && !b.port.busy());
    }
    Board refused;
    refused.requestResult = D::Refused;
    assert(!refused.begin(M::UFCS) && refused.requests == 1 && !refused.stops);
    assert(!refused.port.busy() && refused.session.reason() == R::Denied);
    Board uncertain;
    uncertain.requestResult = D::Uncertain;
    assert(!uncertain.begin(M::SuperVOOC) && uncertain.port.busy());
    assert(uncertain.stops == 1 && !uncertain.begin(M::UFCS));
    uncertain.ended(12);
    assert(!uncertain.port.busy() && uncertain.requests == 1);
}

static void admissionClock() {
    Board b;
    b.s.observed = 8;
    assert(b.begin(M::UFCS, 2, 10));
    b.charging(M::UFCS);
    b.s.observed = 9; // newer than permit, but before the request
    b.session.service(11);
    assert(b.stops == 1 && b.session.reason() == R::LostEvidence);
    b.ended(12);
    b.reset(13);
    assert(b.begin(M::SuperVOOC, 3, 14)); // fresh earlier sample on reattach
    b.charging(M::SuperVOOC);
    b.s.observed = 14;
    b.session.service(15);
    assert(b.session.activeMode(15) == M::SuperVOOC);
    b.session.cancel(b.session.key(), 16);
    b.ended(17);
    for (unsigned i = 0; i < 4; ++i) {
        Board c;
        c.s.observed = i == 0 ? 11 : 8;
        if (i == 1) c.s.expires = 10;
        if (i == 2) c.wrongEpoch = true;
        if (i == 3) c.wrongTicket = true;
        assert(!c.begin(M::UFCS, 2, 10) && !c.requests && !c.port.busy());
    }
}

static void interruption(M mode) {
    for (unsigned i = 0; i < 23; ++i) {
        Board b;
        assert(b.begin(mode));
        b.charging(mode);
        b.service(11);
        assert(b.session.activeMode(11) == mode);
        uint64_t now = 12;
        switch (i) {
            case 0: b.s.admitted = false; break;
            case 1: b.s.pumpOK = false; break;
            case 2: b.s.powerConfirmed = false; break;
            case 3: b.s.fault = true; break;
            case 4: b.s.protectionOK = false; break;
            case 5: b.s.exclusive = false; break;
            case 6: b.s.attachedSink = false; break;
            case 7: b.s.negotiated = M::None; break;
            case 8: b.s.phy = P::Idle; break;
            case 9: b.s.irq = P::Unknown; break;
            case 10: b.s.dpdm = P::Idle; break;
            case 11: b.s.cpa = P::Idle; break;
            case 12: b.s.stage = T::Pending; break;
            case 13: b.s.stage = T::Denied; break;
            case 14: b.wrongEpoch = true; break;
            case 15: b.wrongTicket = true; break;
            case 16: b.wrongMode = true; break;
            case 17: b.readOK = false; break;
            case 18: b.stale = true; break;
            case 19: now = 10; break;
            case 20: now = 110; break;
            case 21: b.s.usbIdle = false; break;
            case 22: b.charging(mode == M::UFCS ? M::SuperVOOC : M::UFCS); break;
        }
        b.service(now);
        assert(b.stops == 1 && b.session.phase() == F::Stopping && b.port.busy());
        assert(b.session.activeMode(now) == M::None && !b.port.acquire(M::PD, 3));
    }
}

static void reentry() {
    Board b;
    b.reenterSample = true;
    assert(!b.begin(M::UFCS) && !b.requests && !b.port.busy());
    b.reenterSample = false;
    b.reenterRequest = true;
    assert(!b.begin(M::UFCS) && b.requests == 1 && b.stops == 1 && b.port.busy());
    b.reenterSample = true;
    b.ended(11); // nested service cannot release the port
    assert(b.port.busy() && b.stops == 1);
    b.reenterSample = false;
    b.ended(12);
    assert(!b.port.busy());
    Board c;
    assert(c.begin(M::SuperVOOC));
    c.reenterSample = c.reenterStop = true;
    c.service(11);
    assert(c.session.phase() == F::Quarantined && c.stops == 1);
    c.reenterSample = false;
    c.ended(12);
    assert(!c.port.busy() && c.stops == 1);
}

static void drain() {
    Board b;
    assert(b.begin(M::UFCS));
    b.service(30);
    assert(b.session.reason() == R::Timeout && b.stops == 1);
    b.reset(31);
    b.s.stage = T::Ended;
    b.service(31); // missing fence
    b.s.fenced = true;
    b.s.irq = P::UFCS;
    b.service(32); // IRQ still routed
    b.s.irq = P::Idle;
    b.wrongTicket = true;
    b.service(35);
    assert(b.session.phase() == F::Quarantined && b.port.busy());
    b.wrongTicket = false;
    b.s.observed = 29;
    b.session.service(36); // delayed pre-stop proof
    assert(b.port.busy() && !b.begin(M::SuperVOOC, 3, 37) && b.requests == 1);
    b.ended(38);
    assert(!b.port.busy() && b.stops == 1);
    for (D failure : {D::Uncertain, D::Refused}) {
        Board c;
        c.stopResult = failure;
        c.usbDuringRequest = true;
        assert(!c.begin(M::SuperVOOC) && c.session.phase() == F::Quarantined);
        c.port.setUsbPriority(false);
        assert(c.port.usbPriority());
        c.service(12);
        assert(!c.port.acquire(M::PD, 3));
        c.ended(13);
        assert(!c.port.usbPriority() && !c.port.busy() && c.stops == 1);
    }
    Board d;
    assert(d.begin(M::UFCS));
    d.port.setUsbPriority(true);
    d.port.setUsbPriority(false);
    d.service(11);
    assert(d.stops == 1 && d.session.reason() == R::USB);
    d.ended(12);
    assert(!d.port.busy());
}

int main() {
    arbitration();
    rejection();
    admissionClock();
    reentry();
    for (M m : {M::SuperVOOC, M::UFCS}) {
        cycle(m);
        interruption(m);
    }
    drain();
    std::puts("vendor owner callbacks, arbitration, admission, failures and stop fences: OK");
}
