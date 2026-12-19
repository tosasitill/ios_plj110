#ifndef TEST_VENDOR_OWNER_H
#define TEST_VENDOR_OWNER_H
// Host-only tests. No target backend is linked or enabled.
#include "PLJ110VendorChargeSession.h"
#include <cassert>

using S = PLJ110VendorChargeSession;
using M = S::Mode;
using P = S::Path;
using D = S::Dispatch;
using R = S::Reason;
using F = S::Phase;
using T = S::Stage;

static bool same(const S::Key &a, const S::Key &b) {
    return a.epoch == b.epoch && a.ticket == b.ticket && a.mode == b.mode;
}

struct Board {
    PLJ110ChargePortLease port;
    S session;
    S::Sample s = {};
    S::Key submitted = {};
    D requestResult = D::Queued, stopResult = D::Queued;
    bool readOK = true, wrongEpoch = false, wrongTicket = false, wrongMode = false;
    bool usbDuringRequest = false, stale = false;
    bool reenterSample = false, reenterRequest = false, reenterStop = false;
    unsigned reads = 0, requests = 0, stops = 0;

    uint64_t ms = 10, sampleDelay = 0, requestDelay = 0, stopDelay = 0;
    bool clockRegressed = false;
    uint64_t at(uint64_t time) { if (ms < time) ms = time; return time; }
    Board() : session(port, {this, sample, request, stop,
        [](void *ctx) { return static_cast<Board *>(ctx)->ms; }}) {
        port.setUsbPriority(false);
        s.usbIdle = s.attachedSink = s.exclusive = s.protectionOK = true;
        reset(10);
    }
    void paths(P p) { s.cpa = s.phy = s.irq = s.dpdm = p; }
    void reset(uint64_t now) {
        paths(P::Idle);
        s.stage = T::Available;
        s.observed = now;
        s.expires = now + 100;
        s.negotiated = M::None;
        s.fenced = s.powerConfirmed = s.pumpOK = s.admitted = false;
    }
    bool begin(M mode, uint64_t epoch = 2, uint64_t now = 10) {
        return session.begin(mode, epoch, at(now), now + 20, 5);
    }
    void service(uint64_t now) { s.observed = now; session.service(at(now)); }
    void charging(M mode) {
        paths(mode == M::SuperVOOC ? P::VOOC : P::UFCS);
        s.stage = T::Charging;
        s.negotiated = mode;
        s.admitted = s.pumpOK = s.powerConfirmed = true;
    }
    void ended(uint64_t now) {
        reset(now);
        s.stage = T::Ended;
        s.fenced = true;
        service(now);
    }
    static bool sample(void *ctx, const S::Key &k, S::Sample &out) {
        Board &b = *static_cast<Board *>(ctx);
        assert(b.port.owns(k.mode, k.epoch, k.ticket));
        ++b.reads;
        b.ms += b.sampleDelay;
        if (b.clockRegressed) --b.ms;
        if (b.reenterSample) b.session.service(b.s.observed);
        if (!b.readOK) return false;
        if (!b.stale) ++b.s.sequence;
        out = b.s;
        out.key = k;
        if (b.wrongEpoch) --out.key.epoch;
        if (b.wrongTicket) ++out.key.ticket;
        if (b.wrongMode) out.key.mode = M::PD;
        return true;
    }
    static D request(void *ctx, const S::Key &k, uint64_t permit) {
        Board &b = *static_cast<Board *>(ctx);
        assert(b.port.owns(k.mode, k.epoch, k.ticket));
        assert(permit == b.s.sequence && !b.port.usbPriority());
        assert(!b.port.acquire(M::PD, k.epoch));
        b.submitted = k;
        ++b.requests;
        b.ms += b.requestDelay;
        if (b.reenterRequest) b.session.cancel(k, b.s.observed);
        if (b.usbDuringRequest) b.port.setUsbPriority(true);
        b.s.stage = T::Pending;
        return b.requestResult;
    }
    static D stop(void *ctx, const S::Key &k) {
        Board &b = *static_cast<Board *>(ctx);
        assert(b.port.owns(k.mode, k.epoch, k.ticket) && same(b.submitted, k));
        assert(!b.port.acquire(M::PD, k.epoch));
        ++b.stops;
        b.ms += b.stopDelay;
        if (b.reenterStop) b.session.service(b.s.observed);
        return b.stopResult;
    }
};

#endif
