// In-memory FIFO, not a mock of controller transfer logic. Drive the same
// SC8547D owner constructor, CPA, status sample and drain as a board binding.
struct Fifo {
    using Bus = PLJ110MT6993I2C1;
    Fixture b;
    uint32_t csr[64] = {};
    uint64_t ns = 0;
    unsigned pins = 0, releases = 0, writes = 0, starts = 0, acks = 0;
    uint8_t index = 0, data = 0;
    bool isolated = false, pinned = false;
    enum Fault { None, Unavailable, Gate, Pins, BusyDMA, WrongRate, WrongChip,
        Nack, ExtraStatus, Short, Timeout, Revoked, LostWrite, LostRelease } fault = None;
    void *afterStart = nullptr;
    void (*onStart)(void *) = nullptr;
    Bus bus;
    A adapter;
    Fifo() : bus(io()), adapter(b.port, native(), bus) {
        csr[0x10/4] = 0x2c;
        csr[0x94/4] = 0xea; // unrelated device's old target, never START it
        csr[0x20/4] = csr[0x2c/4] = 32;
        csr[0x48/4] = 4;
        csr[0x34/4] = 3;
    }
    A::Provider native() {
        auto p = b.ops();
        p.readByte = nullptr;
        return p;
    }
    Bus::IO io() {
        return {this,
            [](void *p, const A::Key &k, uint64_t seq, Bus::Pin &pin) {
                auto &f = *static_cast<Fifo *>(p);
                assert(!f.pinned && f.b.locked && f.b.frame.sequence == seq);
                assert(f.b.port.owns(k.mode, k.epoch, k.ticket));
                if (f.fault == Unavailable) return false;
                f.pinned = true;
                pin = {++f.pins, f.fault == WrongRate ? 249600000u : 124800000u};
                return true;
            },
            [](void *p, const A::Key &, uint64_t seq, const Bus::Pin &pin) {
                auto &f = *static_cast<Fifo *>(p);
                assert(f.pinned && pin.generation == f.pins && f.b.frame.sequence == seq);
                return !(f.fault == Revoked && f.starts);
            },
            [](void *p, const Bus::Pin &pin, bool clean) {
                auto &f = *static_cast<Fifo *>(p);
                assert(f.pinned && f.b.locked && pin.generation == f.pins);
                ++f.releases;
                f.pinned = false;
                f.isolated = !clean;
                return f.fault != LostRelease;
            },
            [](void *p, uint32_t address, uint32_t &v) {
                auto &f = *static_cast<Fifo *>(p);
                assert(f.pinned);
                switch (address) {
                    case 0x13a50e00: v = f.fault == Gate; break;
                    case 0x16640014: v = 0; break;
                    case 0x1002d610: v = f.fault == Pins ? 0 : 0x101; break;
                    case 0x1002d260: v = 0x30; break;
                    case 0x16380008: v = f.fault == BusyDMA; break;
                    default:
                        assert(address > 0x13950000 && address < 0x13950100 && !(address & 3));
                        v = f.csr[(address & 255)/4];
                }
                return true;
            },
            [](void *p, uint32_t address, uint32_t v) {
                auto &f = *static_cast<Fifo *>(p);
                assert(f.pinned && address > 0x13950000 && address < 0x13950100);
                ++f.writes;
                auto &r = f.csr;
                switch (address & 255) {
                    case 0x10: case 0x14: case 0x18: case 0x44: case 0x94:
                        r[(address & 255)/4] = v;
                        return f.fault != LostWrite;
                    case 0x38: assert(v == 1 && !r[0xf4/4]); return true;
                    case 0x0c:
                        assert(v == 1 && r[3] == 1);
                        ++f.acks;
                        r[3] = 0;
                        return true;
                    case 0x24:
                        assert(v == 1 && r[0x10/4] == 0x3a && r[0x94/4] == 0xd4);
                        assert(r[0x14/4] == 1 && r[0x44/4] == 1 && r[0x18/4] == 2);
                        assert(r[0xf4/4] == 1 && !r[3]);
                        ++f.starts;
                        if (f.onStart) f.onStart(f.afterStart);
                        if (f.fault == Timeout) { r[0x24/4] = 1; return true; }
                        r[3] = f.fault == Nack ? 2 : f.fault == ExtraStatus ? 9 : 1;
                        if (f.fault == Short) r[0xf4/4] = 0;
                        if (f.index == 0x36) f.data = f.fault == WrongChip ? 0 : 0x49;
                        else if (f.index == 0x2b) f.data = f.b.ctrl;
                        else { assert(f.index == 0x07); f.data = f.b.pump; }
                        return true;
                    default: assert(false); return false;
                }
            },
            [](void *p, uint32_t address, uint8_t &out) {
                auto &f = *static_cast<Fifo *>(p);
                assert(f.pinned && address == 0x13950000 && !f.csr[3] && f.csr[0xf4/4] == 1);
                f.csr[0xf4/4] = 0;
                out = f.data;
                return true;
            },
            [](void *p, uint32_t address, uint8_t value) {
                auto &f = *static_cast<Fifo *>(p);
                assert(f.pinned && address == 0x13950000 && !f.csr[0xf4/4]);
                f.index = value;
                f.csr[0xf4/4] = 1;
                return true;
            },
            [](void *p) { return static_cast<Fifo *>(p)->ns; },
            [](void *p, unsigned us) { static_cast<Fifo *>(p)->ns += 1000ull * us; }};
    }
};

static void mt6993I2C1() {
    for (M mode : {M::SuperVOOC, M::UFCS}) {
        Fifo f;
        auto &b = f.b;
        assert(f.adapter.begin(mode, 4, 10, 40, 4));
        assert(f.starts == 3 && f.acks == 3 && !b.reads && b.submits == 1);
        b.charge();
        b.frame.observed = 11;
        f.adapter.service(b.at(11));
        assert(f.adapter.activeMode(11) == mode);
        f.adapter.cancel(f.adapter.key(), b.at(12));
        b.reset(13);
        b.frame.stopConfirmed = b.frame.workDrained = true;
        f.adapter.service(13);
        assert(!b.port.busy() && f.starts == 9 && f.acks == 9 && f.releases == 3);
        assert(f.csr[0x10/4] == 0x2c && f.csr[0x94/4] == 0xea && !f.csr[0x14/4]);
        assert(!f.csr[0x18/4] && !f.csr[0x44/4] && !f.bus.quarantined());
    }
    for (int i = Fifo::Unavailable; i <= Fifo::LostRelease; ++i) {
        Fifo f;
        f.fault = static_cast<Fifo::Fault>(i);
        assert(!f.adapter.begin(M::UFCS, 4, 10, 40, 4));
        assert(!f.b.submits && !f.b.reads && !f.pinned && !f.b.locked && f.pins == f.releases);
        if (i < Fifo::WrongChip) assert(!f.writes && !f.bus.quarantined());
        if (i == Fifo::WrongChip) assert(f.starts == 1 && f.acks == 1 && !f.bus.quarantined());
        if (i > Fifo::WrongChip) {
            assert(f.bus.quarantined());
            if (i != Fifo::LostRelease) assert(f.isolated && !f.acks);
            assert(!f.adapter.begin(M::SuperVOOC, 5, f.b.at(11), 40, 4) && f.pins == 1);
        }
        if (i == Fifo::Timeout) assert(f.ns == 50000000);
    }
    Fifo f;
    A ambiguous(f.b.port, f.b.ops(), f.bus);
    assert(!ambiguous.begin(M::UFCS, 4, 10, 40, 4) && !f.pins && !f.b.reads);
}
