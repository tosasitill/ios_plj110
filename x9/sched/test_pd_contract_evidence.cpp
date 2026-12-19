// Synthetic typed events only. No provider, wire packet, MMIO or kernel symbols.
#include "PLJ110PDContractEvidence.h"
#include <cassert>
#include <initializer_list>

using PD = PLJ110PDContractEvidence;
static int port, other;
static const PD::Capability offers[] = {
    {PD::Fixed, 5000, 5000, 500}, {PD::PPS, 3300, 5500, 500}
};
static const PD::Message trace[] = {
    {PD::AttachSink, 1, 1, 1, 20, 0, 0, 0, 0},
    {PD::SourceCaps, 1, 2, 2, 20, 0, 0, 0, 0},
    {PD::RequestSent, 1, 3, 3, 20, 1, 2, 5000, 500},
    {PD::Accepted, 1, 4, 4, 20, 1, 0, 0, 0},
    {PD::PowerReady, 1, 5, 5, 20, 1, 0, 0, 0}
};
static const PD::Readback fresh = {1, 5, 20, 1, 2, 5000, 500, PD::PPS, true, true};
static void feed(PD &p, unsigned count = 5) {
    for (unsigned i = 0; i < count; ++i)
        p.consume(&port, i + 1, trace[i], offers, 2);
}

int main() {
    for (unsigned i = 0; i <= 5; ++i) {
        PD p(&port); feed(p, i);
        assert(p.inspect(&port, 5, fresh) == (i == 5 ? PD::PPS : PD::Unknown));
    }
    PD fixed(&port);
    for (auto m : trace) {
        if (m.event == PD::RequestSent) m.position = 1;
        fixed.consume(&port, m.observed, m, offers, 2);
    }
    auto f = fresh;
    f.position = 1; f.selected = PD::Fixed;
    assert(fixed.inspect(&port, 5, f) == PD::Fixed); // APDO offered, not selected
    assert(fixed.inspect(&port, 5, fresh) == PD::Unknown);

    for (auto end : {PD::Detached, PD::Reset, PD::Fault, PD::Rejected,
                     PD::LostOwner, PD::TimedOut, PD::SourceCaps}) {
        PD p(&port); feed(p);
        p.consume(&port, 6, {end, 1, 6, 6, 20, 0, 0, 0, 0}, offers, 2);
        assert(p.inspect(&port, 6, fresh) == PD::Unknown);
        feed(p); // replay of the same epoch cannot re-establish a contract
        assert(p.inspect(&port, 6, fresh) == PD::Unknown);
    }
    for (int i = 0; i < 10; ++i) {
        PD p(&port); feed(p);
        auto r = fresh;
        if (i == 0) r.explicitContract = false;
        if (i == 1) r.attachedSink = false;
        if (i == 2) r.epoch++;
        if (i == 3) r.transaction++;
        if (i == 4) r.position--;
        if (i == 5) r.ma--;
        if (i == 6) r.mv--;
        if (i == 7) r.observed--;
        if (i == 8) r.observed++;
        if (i == 9) r.expires = 5;
        assert(p.inspect(&port, 5, r) == PD::Unknown);
        assert(p.inspect(&port, 5, fresh) == PD::Unknown);
    }
    for (int i = 0; i < 10; ++i) {
        PD p(&port);
        for (auto m : trace) {
            if (m.event == PD::RequestSent) {
                if (i == 0) m.position = 0;
                if (i == 1) m.position = 3;
                if (i == 2) m.ma++;
                if (i == 3) m.mv = 3000;
                if (i == 4) m.mv = 6000;
                if (i == 5) m.sequence++;
                if (i == 6) m.epoch++;
            }
            if (i == 7 && m.event == PD::Accepted) continue;
            if (i == 8 && m.event == PD::PowerReady) m.transaction++;
            p.consume(&port, m.observed, m, offers, i == 9 ? 8 : 2);
        }
        assert(p.inspect(&port, 5, fresh) == PD::Unknown);
    }
    PD p(&port); feed(p);
    assert(p.inspect(&other, 5, fresh) == PD::Unknown);
    PD expired(&port); feed(expired);
    auto renewed = fresh; renewed.expires = 21;
    assert(expired.inspect(&port, 20, renewed) == PD::Unknown);
    assert(expired.inspect(&port, 5, fresh) == PD::Unknown);
    PD replay(&port); feed(replay);
    replay.invalidate();
    for (unsigned epoch : {1u, 2u}) {
        for (auto m : trace) {
            m.epoch = epoch;
            m.observed += epoch * 5;
            replay.consume(&port, m.observed, m, offers, 2);
        }
        auto r = fresh;
        r.epoch = epoch;
        r.observed += epoch * 5;
        assert(replay.inspect(&port, r.observed, r) == (epoch == 1 ? PD::Unknown : PD::PPS));
    }
    PD wrongPolicy(&port); feed(wrongPolicy);
    auto mismatch = fresh; mismatch.selected = PD::Fixed;
    assert(wrongPolicy.inspect(&port, 5, mismatch) == PD::Unknown);
    PD gap(&port); feed(gap, 4);
    auto late = trace[4]; late.observed = 20; late.expires = 30;
    gap.consume(&port, 20, late);
    auto read = fresh; read.observed = 20; read.expires = 30;
    assert(gap.inspect(&port, 20, read) == PD::Unknown);
    PD torn(&port); feed(torn, 4);
    torn.consume(&other, 5, trace[4]);
    assert(torn.inspect(&port, 5, fresh) == PD::Unknown);
    PD none(nullptr); feed(none);
    assert(none.inspect(nullptr, 5, fresh) == PD::Unknown);
}
