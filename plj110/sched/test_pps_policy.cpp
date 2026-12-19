#include "test_pps_owner.h"
#include <initializer_list>

using R = FakePD::R;
using A = FakePD::A;
using S = FakePD::S;
using PD = FakePD::PD;
using End = FakePD::End;
using Mode = PLJ110ChargePortMode;
struct Fixture : PLJ110ChargePortLease {
    FakePD f;
    Fixture() : f(*this) { setUsbPriority(false); }
};

static void refresh() {
    Fixture p; auto &f = p.f;
    f.start();
    assert(f.sends == 1 && f.checks == 0 && f.policy.nextWakeMS() == 13);
    assert(f.tick(3) == R::Pending && f.sends == 1);
    assert(f.complete() == R::PPS && f.checks == 1);
    // Refresh is timed from the observed RequestSent, not the PS_RDY.
    assert(f.policy.nextWakeMS() == 44);
    assert(f.tick(43) == R::PPS && f.sends == 1);
    assert(f.tick(44) == R::Pending && f.sends == 2);
    assert(f.last.action == A::RefreshPPS && f.last.position == 2 &&
           f.last.mv == 5000 && f.last.ma == 500 && f.last.transaction == 2);
    assert(f.tick(44) == R::Pending && f.sends == 2);
    assert(f.complete() == R::PPS && f.policy.nextWakeMS() == 85);
    assert(f.send(PD::Detached) == R::Off && f.reason == End::Detached && !p.busy());
    assert(f.attach() == R::Off && f.claims == 1);
    ++f.epoch; ++f.grant.epoch; f.grant.observed = f.now + 1;
    f.start(); assert(f.complete() == R::PPS);
    assert(f.policy.stop() == R::Off && !p.busy());
}

static void retune() {
    for (unsigned i = 0; i < 12; ++i) {
        Fixture p; auto &f = p.f;
        f.start();
        if (i != 8) assert(f.complete() == R::PPS);
        f.grant.observed = ++f.now;
        f.grant.ppsMV = 4980;
        switch (i) {
            case 0: f.grant.observed = 2; break; // recycled grant
            case 1: f.grant.ppsMV = 5000; break; // unchanged
            case 2: f.grant.ceilingMV = 4980; break; // existing path no longer safe
            case 3: f.grant.ppsMA = f.grant.ceilingMA = 550; break; // above APDO
            case 4: f.grant.ppsMV = f.grant.ceilingMV = 6000; break;
            case 5: f.grant.ppsMV = 4979; break;
            case 6: f.grant.ppsAllowed = false; break;
            case 7: f.validProof = false; break;
            case 8: break; // first request still in flight
            case 9: f.grant.refreshAfterMS++; break;
            case 10: p.setUsbPriority(true); break;
            case 11: f.grant.protectedPath = false; break;
        }
        assert(f.policy.retune(&f, 1, f.ticket, f.now) == R::Off);
        assert(f.sends == 1 && f.quiesces == 1 && !p.busy());
    }
    Fixture p; auto &f = p.f;
    f.start();
    assert(f.complete() == R::PPS);
    f.grant.observed = ++f.now;
    f.grant.ppsMA = 450;
    assert(f.policy.retune(&f, 1, f.ticket, f.now) == R::Pending);
    assert(f.sends == 2 && f.last.action == A::RetunePPS && f.last.ma == 450);
    assert(f.send(PD::RequestSent) == R::Pending && f.send(PD::Rejected) == R::Pending);
    assert(f.sends == 3 && f.last.action == A::Fixed && f.complete() == R::Fixed);
    assert(f.policy.stop() == R::Off);
}

static void fallback() {
    for (int i = 0; i < 5; ++i) {
        Fixture p; auto &f = p.f;
        if (i == 0) f.grant.ppsAllowed = false;
        if (i == 1) f.caps[1].maxMA = 450; // no silent down-round
        if (i == 2) f.ppsResult = S::RefusedBeforeSend;
        assert(f.attach() == R::Pending && f.offer(i == 4 ? 1 : 2) == R::Pending);
        if (i == 3) {
            assert(f.send(PD::RequestSent) == R::Pending);
            assert(f.send(PD::Rejected) == R::Pending);
        }
        assert(f.sends == (i == 2 || i == 3 ? 2u : 1u));
        assert(f.last.action == A::Fixed && f.last.position == 1 &&
               f.last.mv == 5000 && f.last.ma == f.grant.fixedMA);
        assert(!f.checks && f.complete() == R::Fixed);
        const unsigned submitted = f.sends;
        assert(f.tick(90) == R::Fixed && f.sends == submitted);
        assert(f.policy.stop() == R::Off);
    }
    Fixture p; auto &f = p.f;
    f.start(); assert(f.complete() == R::PPS);
    f.ppsResult = S::RefusedBeforeSend;
    assert(f.tick(44) == R::Pending && f.sends == 3 && f.last.action == A::Fixed);
    assert(f.complete() == R::Fixed && f.tick(120) == R::Fixed);
    assert(f.policy.stop() == R::Off);
}

static void limits() {
    for (int i = 0; i < 24; ++i) {
        Fixture p; auto &f = p.f;
        assert(f.attach() == R::Pending);
        auto &g = f.grant;
        switch (i) {
            case 0: g.protectedPath = false; break;
            case 1: g.attachedSink = false; break;
            case 2: g.ceilingMA = 499; break;
            case 3: g.ceilingMV = 4999; break;
            case 4: g.ppsMV = 4999; break;
            case 5: g.ppsMA = 499; break;
            case 6: g.refreshAfterMS = 0; break;
            case 7: g.requestLifetimeMS = g.refreshAfterMS; break;
            case 8: g.expires = f.now + 1; break;
            case 9: g.epoch++; break;
            case 10: g.ppsAllowed = false; g.fixedMA = 0; break;
            case 11: g.ppsAllowed = false; g.fixedMA = 499; break;
            case 12: g.ppsAllowed = false; f.caps[0].maxMA = 490; break;
            case 13: f.caps[1].minMV = 3310; break;
            case 14: f.caps[1].maxMV = 21100; break;
            case 15: f.caps[1].maxMA = 501; break;
            case 16: f.caps[0].minMV = 0; break;
            case 17: f.validGrant = false; break;
            case 18: g.observed = f.now + 2; break;
            case 19: g.requestLifetimeMS = 10001; break;
            case 20: g.ppsMV = 5000000; break; // uV, not mV
            case 21: g.ppsMA = 500000; break;  // uA, not mA
            case 22: g.ppsMA = 0; break;
            case 23: g.ppsMV = 3280; break;
        }
        assert(f.offer() == R::Off && !p.busy() && f.sends == 0 && f.quiesces == 1);
    }
}

static void failure() {
    for (auto e : {PD::Detached, PD::Fault, PD::LostOwner, PD::TimedOut, PD::Reset}) {
        Fixture p; auto &f = p.f;
        f.start(); assert(f.complete() == R::PPS);
        assert(f.send(e) == R::Off && f.sends == 1 && f.quiesces == 1 && !p.busy());
    }
    for (int i = 0; i < 10; ++i) {
        Fixture p; auto &f = p.f;
        f.start();
        auto m = f.message(PD::RequestSent);
        if (i == 0) ++m.epoch;
        if (i == 1) ++m.sequence;
        if (i == 2) ++m.transaction;
        if (i == 3) --m.position;
        if (i == 4) --m.ma;
        if (i == 5) --m.mv;
        if (i == 6) m.observed = 2;
        if (i == 7) m.expires = f.now;
        if (i == 8) m.event = PD::Accepted;
        const void *sender = i == 9 ? static_cast<void *>(&p) : static_cast<void *>(&f);
        assert(f.policy.receive(sender, f.now, m) == R::Off && f.sends == 1 && !p.busy());
    }
    for (int i = 0; i < 7; ++i) {
        Fixture p; auto &f = p.f;
        if (i == 0) f.ppsResult = S::Unknown;
        if (i == 1) f.reenter = true;
        if (i == 2) f.preempt = true;
        if (i == 3) f.deadlineExpired = true;
        if (i == 4) f.ppsResult = f.fixedResult = S::RefusedBeforeSend;
        assert(f.attach() == R::Pending);
        if (i < 5) assert(f.offer() == R::Off);
        else {
            assert(f.offer() == R::Pending);
            if (i == 5) f.validProof = false;
            if (i == 6) f.staleReadback = true;
            assert(f.complete() == R::Off);
        }
        assert(!p.busy() && f.quiesces == 1 && f.sends == (i == 4 ? 2u : 1u));
    }
    for (int i = 0; i < 6; ++i) {
        Fixture p; auto &f = p.f; f.start();
        if (!i) assert(f.tick(13) == R::Off && f.reason == End::Timeout);
        else {
            assert(f.complete() == R::PPS);
            if (i == 1) assert(f.tick(64) == R::Off && f.reason == End::Timeout);
            if (i == 2) { f.grant.ceilingMA = 400; assert(f.tick(44) == R::Off); }
            if (i == 3) { f.grant.ppsMV = 4980; assert(f.tick(44) == R::Off); }
            if (i == 4) { f.grant.protectedPath = false; assert(f.tick(44) == R::Off); }
            if (i == 5) { f.grant.refreshAfterMS = 39; assert(f.tick(44) == R::Off); }
        }
        assert(f.sends == 1 && f.quiesces == 1 && !p.busy());
    }
}

static void lease() {
    for (Mode mode : {Mode::UFCS, Mode::SuperVOOC}) {
        Fixture p; auto &f = p.f;
        uint64_t t = p.acquire(mode, 1);
        assert(t && f.attach() == R::Off && !f.claims && !f.sends && p.owns(mode, 1, t));
        assert(p.release(mode, 1, t));
        ++f.epoch; ++f.grant.epoch; f.grant.observed = f.now + 1;
        f.start(); assert(!p.acquire(mode, f.epoch));
        p.setUsbPriority(true); p.setUsbPriority(false);
        f.quiet = false;
        assert(f.tick(8) == R::Draining && !p.acquire(mode, f.epoch));
        assert(f.tick(9) == R::Draining && f.sends == 1 && p.busy());
        f.quiet = true;
        assert(f.tick(10) == R::Off && !p.busy());
        assert(p.acquire(mode, f.epoch));
    }
    PLJ110ChargePortLease usb;
    FakePD blocked(usb);
    assert(blocked.attach() == R::Off && !blocked.claims);
    Fixture denied; denied.f.acceptClaim = false;
    assert(denied.f.attach() == R::Off && !denied.busy() && !denied.f.quiesces);
    Fixture empty;
    PLJ110PPSPolicy unbound(empty, {});
    auto attach = empty.f.message(PD::AttachSink);
    assert(unbound.receive(nullptr, 2, attach) == R::Off && !empty.busy());
}

static void callbackFences() {
    for (unsigned i = 1; i <= 7; ++i) {
        Fixture p; auto &f = p.f;
        f.start();
        f.badFence = i;
        assert(f.policy.stop() == R::Draining && !p.acquire(Mode::UFCS, 1));
        f.badFence = 0;
        assert(f.tick(10) == R::Off && !p.busy());
    }
    for (unsigned delay = 1; delay <= 3; ++delay) {
        Fixture p; auto &f = p.f;
        assert(f.attach() == R::Pending);
        f.delayed = delay;
        if (delay == 3) {
            assert(f.offer() == R::Pending);
            assert(f.complete() == R::Off);
        } else assert(f.offer() == R::Off);
        assert(!p.busy() && f.quiesces == 1 && f.sends == (delay == 1 ? 0u : 1u));
    }
}

int main() {
    callbackFences();
    refresh();
    retune();
    fallback();
    limits();
    failure();
    lease();
}
