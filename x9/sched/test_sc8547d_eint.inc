// The native parent owns EOI, masking and the workloop; test the actual leaf
// without any physical interrupt registration or EINT/GIC register access.
static void sc8547dEINT() {
    constexpr uint32_t bit = 1u << 29;
    constexpr uint32_t slave = 1u << 28;
    const A::EINTRoute route = {414, 4, 0, 0x12080000, 29, 38, 2, true};
    for (unsigned i = 0; i < 8; ++i) {
        Fifo f;
        auto invalid = route;
        switch (i) {
            case 0: invalid.spi = 38; break;
            case 1: invalid.spiType = 2; break;
            case 2: invalid.instance = 2; break;
            case 3: invalid.base = 0x13080000; break;
            case 4: invalid.local = 28; break;
            case 5: invalid.gpio = 37; break;
            case 6: invalid.gpioType = 0; break;
            case 7: invalid.oneShot = false; break;
        }
        A a(f.b.port, f.native(), f.bus, invalid);
        assert(!a.begin(M::UFCS, 4, 10, 40, 4) && !f.pins);
        assert(a.reason() == R::Unbound);
    }
    for (M m : {M::SuperVOOC, M::UFCS}) {
        Fifo f;
        Fixture &b = f.b;
        A a(b.port, f.native(), f.bus, route);
        assert(a.begin(m, 4, 10, 40, 4));
        const A::Key k = a.key();
        A::Edge edge = {slave, bit, slave, slave, slave,
                        m == M::SuperVOOC, m == M::UFCS, 11, 15};
        A::Notice n, duplicate;
        assert(!a.capture(&b, k, edge, n));
        edge.stat |= bit;
        assert(!a.capture(&f.bus, k, edge, n));
        auto stale = k;
        ++stale.epoch;
        assert(!a.capture(&b, stale, edge, n));
        assert(a.capture(&b, k, edge, n));
        assert(!a.capture(&b, k, edge, duplicate));
        assert(!a.interrupt(&b, 11, {k, 1, 11, 15, 38, true, false}));
        assert(f.starts == 3 && !b.voocIRQs && !b.ufcsIRQs);
        b.routed();
        b.frame.observed = 11;
        assert(a.service(n, b.at(11)) && a.phase() == F::Waiting);
        assert(!a.service(n, b.at(11)));
        edge.observed = 12;
        assert(a.capture(&b, k, edge, duplicate));
        assert(!a.service(n, b.at(12))); // old notice never consumes the new slot
        b.charge();
        b.frame.observed = 12;
        assert(a.service(duplicate, b.at(12)) && a.activeMode(12) == m);
        assert(b.voocIRQs + b.ufcsIRQs == 2 && f.starts == 9);
        edge.observed = 13;
        assert(a.capture(&b, k, edge, n));
        a.cancel(k, b.at(13));
        assert(!a.capture(&b, k, edge, duplicate));
        b.reset(14);
        b.frame.stopConfirmed = b.frame.workDrained = true;
        a.service(b.at(14));
        assert(!b.port.busy());
        b.reset(15);
        assert(a.begin(m, 5, 15, 40, 4));
        assert(!a.service(n, b.at(15)) && !a.capture(&b, k, edge, n));
        assert(a.phase() == F::Waiting && b.stops == 1);
    }
    for (unsigned i = 0; i < 8; ++i) {
        Fifo f;
        Fixture &b = f.b;
        A a(b.port, f.native(), f.bus, route);
        assert(a.begin(M::UFCS, 4, 10, 40, 4));
        A::Edge e = {bit, bit, 0, 0, 0, false, true, 11, 15};
        A::Notice n;
        switch (i) {
            case 0: e.maskedAfter = 0; break;
            case 1: e.sensitivity = bit; break;
            case 2: e.polarity = bit; break;
            case 3: e.software = bit; break;
            case 4: e.voocphyEnabled = true; break;
            case 5: e.expires = 11; break;
            case 6: b.port.setUsbPriority(true); break;
            case 7: break; // lost queued notice
        }
        assert(a.capture(&b, a.key(), e, n));
        if (i == 7) a.service(b.at(12));
        else assert(!a.service(n, b.at(12)));
        assert(!b.ufcsIRQs && !b.voocIRQs && b.stops == 1 && f.starts == 3);
        assert(a.phase() == F::Stopping && !a.service(n, b.at(13)));
    }
}
