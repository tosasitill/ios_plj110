// Drive the actual MT6993 chained dispatcher and one-shot life cycle. Only
// the SecureDT data, provider operations and register pages are in memory.
struct IRQDomain {
    using E = PLJ110MT6993EINT;
    E domain;
    E::Shot shot;
    uint32_t regs[5][1024] = {};
    A::Notice n;
    A *owner = nullptr;
    Fixture *board = nullptr;
    A::Edge edge = {};
    bool open = false, allowRearm = true;
    unsigned writes = 0;
    explicit IRQDomain(bool readOnly = false) {
        matrix = {1,0x6800000,414,4,{0x12080000,0x12880000,0x13080000,0x13850000,0x1c54a000},{},0};
        for (unsigned i = 0; i < PLJ110_EINT_LINES; ++i) matrix.pin[i] = i;
        std::swap(matrix.pin[28],matrix.pin[37]); std::swap(matrix.pin[29],matrix.pin[38]);
        std::swap(matrix.pin[146],matrix.pin[61]);
        E::Bank banks[5];
        for (unsigned i = 0; i < 5; ++i) banks[i] = {matrix.base[i], 4096, regs[i]};
        E::Parent p = {};
        p.context = this;
        p.holds = [](void *, uint64_t g) { return g == 17; };
        p.deliver = [](void *ctx, const E::Event &e) {
            auto &x = *static_cast<IRQDomain *>(ctx);
            if (!x.domain.take(ctx, e, e.trigger(), x.shot)) return false;
            A &a = *x.owner;
            A::Key k = a.key(), stale = k;
            ++stale.epoch;
            A::Notice bad;
            assert(!a.capture(ctx, k, x.shot, x.edge, bad));
            assert(!a.capture(x.board, stale, x.shot, x.edge, bad));
            bool taken = a.capture(x.board, k, x.shot, x.edge, x.n);
            assert(!a.capture(x.board, k, x.shot, x.edge, bad));
            return taken;
        };
        p.fenced = [](void *, uint64_t) { return true; };
        if (!readOnly) p.issue = [](void *ctx, const E::Command &c) {
            auto &x = *static_cast<IRQDomain *>(ctx);
            uint32_t *r = x.regs[c.event.bank];
            ++x.writes;
            if (c.op == E::Operation::Mask) r[0x80/4] |= c.bit;
            if (c.op == E::Operation::Ack) r[0] &= ~c.bit;
            if (c.op == E::Operation::Rearm) {
                if (!x.allowRearm) return false;
                r[0x80/4] &= ~c.bit;
            }
            return true;
        };
        open = domain.bind(p, 17, banks);
        assert(open);
    }
    void stop() {
        assert(open && domain.stop(this, 17));
        open = false;
    }
    ~IRQDomain() { if (open) stop(); }
    bool fire(A &a, Fixture &b, const A::Edge &e, unsigned index = 29) {
        owner = &a;
        board = &b;
        edge = e;
        regs[0][0] = 1u << index;
        return domain.dispatch(this, 17, 446);
    }
    bool rearm() { return domain.rearm(this, shot); }
};

static void sc8547dEINT() {
    constexpr uint32_t bit = 1u << 29;
    const A::EINTRoute route = {414, 4, 0, 0x12080000, 29, 38, 2, true};
    for (unsigned i = 0; i <= sizeof(topology); ++i) {
        Fifo f;
        IRQDomain irq;
        const auto saved = topology;
        if (i == sizeof(topology)) --topologySize;
        else reinterpret_cast<uint8_t *>(&topology)[i] ^= 1;
        A a(f.b.port, f.native(), f.bus, route, irq.domain, 17);
        assert(!a.begin(M::UFCS, 4, 10, 40, 4) && !f.pins && !f.b.submits);
        topology = saved;
        topologySize = sizeof(topology);
    }
    for (unsigned i = 0; i < 10; ++i) {
        Fifo f;
        IRQDomain irq(i == 8);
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
        A a(f.b.port, f.native(), f.bus, invalid, irq.domain, i == 9 ? 16 : 17);
        assert(!a.begin(M::UFCS, 4, 10, 40, 4) && !f.pins && !f.b.submits);
        if (i < 8) assert(a.reason() == R::Unbound);
    }
    for (M m : {M::SuperVOOC, M::UFCS}) {
        Fifo f;
        IRQDomain irq;
        Fixture &b = f.b;
        A a(b.port, f.native(), f.bus, route, irq.domain, 17);
        assert(a.begin(m, 4, 10, 40, 4));
        const A::Key k = a.key();
        A::Edge edge = {m == M::SuperVOOC, m == M::UFCS, 11, 15};
        A::Notice bad;
        assert(!a.capture(&b, k, {}, edge, bad));
        assert(irq.fire(a, b, edge));
        const auto first = irq.n;
        assert(!a.capture(&b, k, irq.shot, edge, bad));
        assert(!a.interrupt(&b, 11, {k, 1, 11, 15, 38, true, false}));
        assert(f.starts == 3 && !b.voocIRQs && !b.ufcsIRQs && irq.writes == 2);
        b.routed();
        b.frame.observed = 11;
        assert(a.service(first, b.at(11)) && a.phase() == F::Waiting);
        assert(!a.service(first, b.at(11)) && irq.rearm() && !irq.rearm());
        edge.observed = 12;
        assert(irq.fire(a, b, edge));
        assert(!a.service(first, b.at(12))); // old notice never consumes a new slot
        b.charge();
        b.frame.observed = 12;
        assert(a.service(irq.n, b.at(12)) && a.activeMode(12) == M::None);
        assert(irq.rearm() && a.activeMode(12) == m && irq.writes == 6);
        assert(b.voocIRQs + b.ufcsIRQs == 2 && f.starts == 9);
        edge.observed = 13;
        assert(irq.fire(a, b, edge));
        assert(a.activeMode(13) == M::None);
        a.cancel(k, b.at(13));
        assert(!a.service(irq.n, b.at(13)));
        b.reset(14);
        b.frame.stopConfirmed = b.frame.workDrained = true;
        a.service(b.at(14));
        assert(b.port.busy() && f.starts == 9); // native fence has not retired the pending shot
        assert(irq.rearm()); // independent parent completed cancellation and fenced workers
        a.service(b.at(14));
        assert(!b.port.busy());
        b.reset(15);
        assert(a.begin(m, 5, 15, 40, 4));
        assert(!a.service(irq.n, b.at(15)) && !a.capture(&b, k, irq.shot, edge, bad));
        assert(a.phase() == F::Waiting && b.stops == 1);
    }
    for (M mode : {M::UFCS, M::SuperVOOC}) {
        for (unsigned i = 0; i < badPaths; ++i) {
            Fifo f;
            IRQDomain irq;
            Fixture &b = f.b;
            A a(b.port, f.native(), f.bus, route, irq.domain, 17);
            assert(a.begin(mode, 4, 10, 40, 4));
            b.charge();
            b.frame.observed = 11;
            b.damage = i;
            a.service(b.at(11));
            assert(a.phase() == F::Stopping && a.activeMode(11) == M::None);
            assert(f.starts == 3 && b.stops == 1 && !f.pinned && !b.locked);
        }
    }
    for (unsigned i = 0; i < 13; ++i) {
        Fifo f;
        IRQDomain irq;
        Fixture &b = f.b;
        A a(b.port, f.native(), f.bus, route, irq.domain, 17);
        assert(a.begin(M::UFCS, 4, 10, 40, 4));
        A::Edge e = {false, true, 11, 15};
        switch (i) {
            case 0: irq.regs[0][0x080/4] = bit; break;
            case 1: irq.regs[0][0x140/4] = bit; break;
            case 2: irq.regs[0][0x300/4] = bit; break;
            case 3: irq.regs[0][0x200/4] = bit; break;
            case 4: e.voocphyEnabled = true; break;
            case 5: e.expires = 11; break;
            case 6: b.port.setUsbPriority(true); break;
        }
        bool fired = irq.fire(a, b, e, i == 8 ? 28 : 29); // slave GPIO37
        assert(fired == (i >= 4 && i != 8));
        if (i == 9) assert(irq.rearm()); // invalid early unmask
        if (i == 10) irq.stop();
        if (i == 11) { // lost generation in a FIFO transfer: no retry or ACK
            f.afterStart = &irq;
            f.onStart = [](void *ctx) { static_cast<IRQDomain *>(ctx)->stop(); };
        }
        b.routed();
        b.frame.observed = 12;
        if (!fired || i == 7) a.service(b.at(12)); // withdrawn domain or lost notice
        else if (i == 12) {
            assert(a.service(irq.n, b.at(12)));
            irq.allowRearm = false;
            assert(!irq.rearm());
            a.service(b.at(13));
        } else assert(!a.service(irq.n, b.at(12)));
        assert(!b.voocIRQs && b.ufcsIRQs == (i >= 11 ? 1u : 0u) && b.stops == 1);
        assert(f.starts == (i == 11 ? 4u : i == 12 ? 6u : 3u));
        if (i == 11) assert(f.bus.quarantined() && f.isolated && f.acks == 3);
        assert(a.phase() == F::Stopping && !a.service(irq.n, b.at(13)));
    }
}
