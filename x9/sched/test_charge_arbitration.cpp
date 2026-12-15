// Both production policy classes, one lease and two memory-only owner adapters.
#include "test_vendor_owner.h"
#include "test_pps_owner.h"
#include <cstdio>
#include <initializer_list>

using PDResult = FakePD::R;

static void blockedPD(Board &b, uint64_t now) {
    // Fresh listener each time so a prior rejected epoch cannot mask a leak.
    FakePD contender(b.port);
    contender.now = now - 1;
    contender.grant.observed = now;
    assert(contender.attach() == PDResult::Off);
    assert(!contender.claims && !contender.sends && b.port.busy());
}

static void vendorFirst(M mode) {
    Board b;
    assert(b.begin(mode, 1));
    b.charging(mode);
    b.service(11);
    assert(b.session.activeMode(11) == mode);
    blockedPD(b, 12);

    // A short-lived USB demand must not escape arbitration between ticks.
    b.port.setUsbPriority(true);
    b.port.setUsbPriority(false);
    assert(b.session.activeMode(12) == M::None);
    b.service(13);
    assert(b.session.reason() == R::USB && b.stops == 1);
    blockedPD(b, 14);
    b.service(18);
    assert(b.session.phase() == F::Quarantined);
    blockedPD(b, 18);

    // A stop callback, an Ended message or line restoration alone is not
    // enough. Require the matching independent terminal fence AND all paths.
    b.reset(19);
    b.s.stage = T::Ended;
    b.service(19);
    blockedPD(b, 19);
    b.s.fenced = true;
    b.s.dpdm = mode == M::UFCS ? P::UFCS : P::VOOC;
    b.service(20);
    blockedPD(b, 20);
    b.ended(21);
    assert(!b.port.busy() && !b.port.usbPriority() && b.stops == 1);

    FakePD pd(b.port);
    pd.now = 21;
    pd.grant.observed = 22;
    pd.start();
    assert(pd.complete() == PDResult::PPS && pd.sends == 1);
    assert(pd.policy.stop() == PDResult::Off && !b.port.busy());
}

static void pdFirst(M mode, bool fixed) {
    Board b;
    FakePD pd(b.port);
    pd.grant.ppsAllowed = !fixed;
    assert(pd.attach() == PDResult::Pending);
    assert(pd.offer() == PDResult::Pending);
    assert(!b.begin(mode, 1) && !b.reads);
    assert(pd.complete() == (fixed ? PDResult::Fixed : PDResult::PPS));
    assert(!b.begin(mode, 1) && !b.reads);

    b.port.setUsbPriority(true);
    b.port.setUsbPriority(false);
    pd.quiet = false;
    assert(pd.tick(11) == PDResult::Draining && pd.sends == 1);
    assert(!b.begin(mode, 1, 11) && !b.requests);
    assert(pd.tick(12) == PDResult::Draining && b.port.busy());
    pd.quiet = true;
    assert(pd.tick(13) == PDResult::Off && !b.port.busy());

    b.reset(14);
    assert(b.begin(mode, 1, 14) && b.requests == 1);
    b.charging(mode);
    b.service(15);
    assert(b.session.activeMode(15) == mode);
    b.session.cancel(b.session.key(), b.at(16));
    b.ended(17);
    assert(!b.port.busy());
}

static void detachedVendor(M mode) {
    Board b;
    assert(b.begin(mode, 1));
    auto key = b.session.key();
    b.session.cancel(key, b.at(11));
    b.session.cancel(key, b.at(12), R::Detached);
    b.ended(13);
    assert(!b.port.busy() && b.session.sawDetach());
    FakePD stale(b.port);
    stale.now = 13;
    stale.grant.observed = 14;
    assert(stale.attach() == PDResult::Off && !stale.claims && !stale.sends);
    FakePD fresh(b.port);
    fresh.now = 14;
    fresh.grant.observed = 15;
    fresh.epoch = fresh.grant.epoch = 2;
    fresh.start();
    assert(fresh.complete() == PDResult::PPS && fresh.sends == 1);
    assert(fresh.policy.stop() == PDResult::Off && !b.port.busy());
}

static void pdRetired(M mode) {
    for (unsigned i = 0; i < 3; ++i) {
        Board b;
        FakePD pd(b.port);
        pd.start();
        assert(pd.complete() == PDResult::PPS);
        if (i == 0) assert(pd.send(FakePD::PD::Detached) == PDResult::Off);
        if (i == 1) {
            pd.quiet = false;
            assert(pd.policy.stop() == PDResult::Draining);
            pd.quiet = true;
            pd.badFence = 3; // previous stop time, before unplug
            assert(pd.send(FakePD::PD::Detached) == PDResult::Draining);
            pd.badFence = 0;
            assert(pd.tick(9) == PDResult::Off && pd.reason == FakePD::End::Cancel);
        }
        if (i == 2) {
            b.port.suspend();
            b.port.setUsbPriority(false);
            assert(b.port.usbPriority() && !b.port.resume());
            assert(pd.tick(9) == PDResult::Off && b.port.resume());
            assert(!b.begin(mode, 2, 10) && !b.requests); // no renewed USB grant
            b.port.setUsbPriority(false);
        }
        b.reset(11);
        assert(!b.begin(mode, 1, 11) && !b.requests);
        assert(b.begin(mode, 2, 11) && b.requests == 1);
        b.port.suspend();
        b.service(12);
        assert(!b.port.resume() && b.session.activeMode(12) == M::None);
        b.ended(13);
        assert(b.port.resume() && b.port.usbPriority());
        b.port.setUsbPriority(false);
        assert(!b.port.acquire(M::PD, 2) && b.port.acquire(M::PD, 3));
    }
}

int main() {
    for (M mode : {M::SuperVOOC, M::UFCS}) {
        pdRetired(mode);
        detachedVendor(mode);
        vendorFirst(mode);
        pdFirst(mode, false);
        pdFirst(mode, true);
    }
    std::puts("shared PD/PPS <-> SUPERVOOC/UFCS arbitration: handoffs, bidirectional detach and PM fences OK");
}
