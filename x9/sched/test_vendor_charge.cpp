#include "test_vendor_owner.h"
#include <cstdio>
#include <initializer_list>

static void arbitration() {
    PLJ110ChargePortLease port;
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
    b.session.cancel(k, b.at(32));
    b.session.cancel(k, b.at(32));
    assert(b.stops == 1 && b.session.activeMode(32) == M::None && b.port.busy());
    b.ended(33);
    assert(!b.port.busy() && b.session.phase() == F::Idle);
    b.reset(34);
    assert(b.begin(other, 2, 34) && b.session.key().ticket != k.ticket);
    b.session.cancel(k, b.at(35), R::Detached);
    assert(b.stops == 1 && b.session.phase() == F::Waiting && !b.session.sawDetach());
    b.session.cancel(b.session.key(), b.at(36), R::Detached);
    b.ended(37);
    assert(b.stops == 2 && !b.port.busy() && b.session.reason() == R::Detached);
    assert(b.session.sawDetach() && !b.port.acquire(M::PD, 2));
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
    b.session.service(b.at(11));
    assert(b.stops == 1 && b.session.reason() == R::LostEvidence);
    b.ended(12);
    b.reset(13);
    assert(b.begin(M::SuperVOOC, 3, 14)); // fresh earlier sample on reattach
    b.charging(M::SuperVOOC);
    b.s.observed = 14;
    b.session.service(b.at(15));
    assert(b.session.activeMode(15) == M::SuperVOOC);
    b.session.cancel(b.session.key(), b.at(16));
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
    b.session.service(b.at(36)); // delayed pre-stop proof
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

static void detachDuringDrain(M mode) {
    for (bool isolated : {false, true}) {
        Board b;
        assert(b.begin(mode));
        const auto key = b.session.key();
        b.session.cancel(key, b.at(11), R::Fault);
        assert(b.stops == 1 && !b.session.sawDetach() && b.session.nextDeadlineMS() == 16);
        if (isolated) b.service(16);
        const uint64_t at = isolated ? 17 : 13;
        auto stale = key;
        ++stale.ticket;
        b.session.cancel(stale, b.at(at), R::Detached);
        assert(!b.session.sawDetach() && b.stops == 1);
        b.session.cancel(key, b.at(at), R::Detached);
        assert(b.session.sawDetach() && b.session.reason() == R::Fault);
        assert(b.session.nextDeadlineMS() == (isolated ? 0u : 16u));
        b.reset(at - 1);
        b.s.stage = T::Ended;
        b.s.fenced = true;
        b.session.service(b.at(at)); // fresh for stop but predates the detach
        assert(b.port.busy() && b.stops == 1);
        b.session.cancel(key, b.at(at + 1), R::Detached); // duplicate
        b.s.observed = at;
        b.session.service(b.at(at + 1));
        assert(!b.port.busy() && b.stops == 1 && b.session.sawDetach());
        for (M other : {M::PD, M::PPS, M::SuperVOOC, M::UFCS})
            assert(!b.port.acquire(other, key.epoch));
        b.reset(at + 2);
        assert(b.begin(mode, key.epoch + 1, at + 2) && !b.session.sawDetach());
        b.session.cancel(key, b.at(at + 3), R::Detached);
        assert(b.stops == 1 && !b.session.sawDetach());
        b.session.cancel(b.session.key(), b.at(at + 4));
        b.ended(at + 5);
        assert(b.port.acquire(M::PD, key.epoch + 1)); // same-cable fallback allowed
    }
    Board b;
    assert(b.begin(mode, UINT64_MAX));
    b.session.cancel(b.session.key(), b.at(11));
    b.session.cancel(b.session.key(), b.at(16), R::Detached);
    assert(b.session.phase() == F::Quarantined && b.stops == 1 && b.port.busy());
    b.ended(17);
    assert(!b.port.busy() && !b.port.acquire(M::PPS, UINT64_MAX));
    assert(!b.port.acquire(M::PD, 1)); // no epoch rollover
}

static void callbackTime(M mode) {
    Board preflight;
    assert(!preflight.session.nextDeadlineMS());
    preflight.sampleDelay = 20;
    assert(!preflight.begin(mode) && preflight.session.reason() == R::Timeout);
    assert(!preflight.requests && !preflight.stops && !preflight.port.busy());

    Board late;
    late.requestDelay = 20;
    assert(!late.begin(mode) && late.session.reason() == R::Timeout);
    assert(late.stops == 1 && late.port.busy() && late.session.nextDeadlineMS() == 35);
    late.ended(31);
    assert(!late.port.busy() && !late.session.nextDeadlineMS());

    Board gap;
    gap.s.expires = 14;
    assert(gap.begin(mode) && gap.session.nextDeadlineMS() == 14);
    gap.charging(mode);
    gap.s.expires = 90;
    gap.sampleDelay = 3;
    gap.service(11); // a new sample may not bridge a gap at the old boundary
    assert(gap.stops == 1 && gap.session.activeMode(14) == M::None);
    assert(gap.session.reason() == R::Timeout && gap.session.nextDeadlineMS() == 19);
    gap.sampleDelay = 0;
    gap.ended(15);
    assert(!gap.port.busy());

    Board running;
    assert(running.begin(mode) && running.session.nextDeadlineMS() == 30);
    running.charging(mode);
    running.service(11);
    assert(running.session.nextDeadlineMS() == 110 && running.session.activeMode(11) == mode);
    running.s.expires = 14;
    running.sampleDelay = 2;
    running.stopDelay = 5;
    running.service(12); // late observation AND stop call used the entire drain budget
    assert(running.stops == 1 && running.session.reason() == R::LostEvidence);
    assert(running.session.phase() == F::Quarantined && !running.session.nextDeadlineMS());
    assert(running.port.busy() && running.session.activeMode(19) == M::None);
    running.reset(20);
    running.s.expires = 22;
    running.s.stage = T::Ended;
    running.s.fenced = true;
    running.service(20); // terminal fence expired while collecting
    assert(running.port.busy());
    running.sampleDelay = 0;
    running.s.exclusive = false;
    running.ended(23);
    assert(running.port.busy());
    running.s.exclusive = true;
    running.ended(24);
    assert(!running.port.busy() && running.stops == 1);

    Board backwards;
    assert(backwards.begin(mode));
    backwards.clockRegressed = true;
    backwards.service(11);
    assert(backwards.session.reason() == R::LostEvidence && backwards.port.busy());
    assert(backwards.session.phase() == F::Quarantined && backwards.stops == 1);
    backwards.clockRegressed = false;
    backwards.ended(12);
    assert(!backwards.port.busy());

    Board far;
    assert(far.session.begin(mode, 7, 10, 99, UINT64_MAX));
    far.session.cancel(far.session.key(), far.at(11));
    assert(far.session.nextDeadlineMS() == UINT64_MAX && far.port.busy());
    far.ended(12);
    assert(!far.port.busy());
}

int main() {
    arbitration();
    rejection();
    admissionClock();
    reentry();
    for (M m : {M::SuperVOOC, M::UFCS}) {
        detachDuringDrain(m);
        callbackTime(m);
        cycle(m);
        interruption(m);
    }
    drain();
    std::puts("vendor owner callbacks, arbitration, admission, failures and stop fences: OK");
}
