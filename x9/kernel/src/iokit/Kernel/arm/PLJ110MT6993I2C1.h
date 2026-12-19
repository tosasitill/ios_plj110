#ifndef PLJ110_MT6993_I2C1_H
#define PLJ110_MT6993_I2C1_H

#include "PLJ110VendorChargeSession.h"
#include "PLJ110MT6993EINT.h"

// PLJ110 I2C1, MT6991-compatible v2 FIFO. The only operation is a fixed
// SC8547D status sample. No chip writes, DMA, reset, remux or gate changes.
// No default MMIO mapping. A qualified parent must pin an initialized bus.
class PLJ110MT6993I2C1 {
public:
    using Key = PLJ110VendorChargeSession::Key;
    struct Pin { uint64_t generation; uint32_t sourceHz; };
    struct IO {
        void *context;
        // Called inside the owning SC8547D snapshot. Pin all bus users
        // (including RT6160), PM, actual parent rate and verified mappings.
        // A failed pin must leave no side effects. valid must also enforce
        // the snapshot lifetime and reject clock/suspend/ownership changes.
        bool (*pin)(void *, const Key &, uint64_t sequence, Pin &);
        bool (*valid)(void *, const Key &, uint64_t sequence, const Pin &);
        // clean=false transfers responsibility to the parent's quarantine,
        // NOT permission to reuse hardware. No automatic recovery/retries.
        bool (*finish)(void *, const Pin &, bool clean);
        // Ordered, barriered accesses to provider-validated physical mappings.
        bool (*read32)(void *, uint32_t, uint32_t &);
        bool (*write32)(void *, uint32_t, uint32_t);
        bool (*read8)(void *, uint32_t, uint8_t &);
        bool (*write8)(void *, uint32_t, uint8_t);
        uint64_t (*nowNS)(void *);
        void (*delayUS)(void *, unsigned);
    };
    explicit PLJ110MT6993I2C1(const IO &io) : io_(io) {}
    PLJ110MT6993I2C1(const PLJ110MT6993I2C1 &) = delete;
    PLJ110MT6993I2C1 &operator=(const PLJ110MT6993I2C1 &) = delete;
    bool ready() const {
        return !quarantined_ && io_.context && io_.pin && io_.valid && io_.finish &&
            io_.read32 && io_.write32 && io_.read8 && io_.write8 && io_.nowNS && io_.delayUS;
    }
    bool quarantined() const { return quarantined_; }

private:
    friend class PLJ110SC8547DOwner;
    enum : uint32_t {
        Base = 0x13950000, DMAEnable = 0x16380008, MainGate = 0x13a50e00,
        PeriGate = 0x16640014, PinMode = 0x1002d610, PinLevel = 0x1002d260,
        Data = 0x00, Mask = 0x08, Status = 0x0c, Control = 0x10, Length = 0x14,
        Count = 0x18, Timing = 0x20, Start = 0x24, Low = 0x2c, HighSpeed = 0x30,
        Config = 0x34, Clear = 0x38, Auxiliary = 0x44, Divider = 0x48,
        Address = 0x94, Fifo = 0xf4
    };
    // Captured once by the owner on the workloop. Never follow a different
    // EINT generation or a new edge in the middle of one FIFO transaction.
    struct Line {
        const PLJ110MT6993EINT *domain;
        uint64_t generation, shot;
        bool current() const {
#if !defined(KERNEL)
            if (!domain) return true; // isolated FIFO host fixtures only
#endif
            return domain && domain->lineMatches(generation, 38, shot);
        }
    };
    struct Transfer {
        Line line;
        const IO &io;
        const PLJ110ChargePortLease &port;
        Key key;
        uint64_t sequence;
        bool draining;
        Pin pin;
        bool dirty;

        bool valid() const {
            return line.current() && pin.generation && port.owns(key.mode, key.epoch, key.ticket) &&
                (draining || !port.usbPriority()) && io.valid(io.context, key, sequence, pin) && line.current();
        }
        bool check(uint32_t address, uint32_t mask, uint32_t value) const {
            uint32_t v = 0;
            return io.read32(io.context, address, v) && (v & mask) == value;
        }
        bool reg(uint32_t off, uint32_t expected) const {
            return check(Base + off, UINT32_MAX, expected);
        }
        bool guard() const {
            return valid() && check(MainGate, 1, 0) && check(PeriGate, 1u << 26, 0) &&
                check(PinMode, 0x1f1f, 0x0101) && check(DMAEnable, 1, 0) &&
                reg(Mask, 0) && valid();
        }
        bool idle(unsigned bytes) const {
            return guard() && check(PinLevel, 0x30, 0x30) && reg(Start, 0) &&
                reg(Status, 0) && check(Base + Fifo, 31, bytes);
        }
        bool timing() const {
            uint32_t h = 0, l = 0, d = 0;
            if (!io.read32(io.context, Base + Timing, h) || !h ||
                !io.read32(io.context, Base + Low, l) ||
                !io.read32(io.context, Base + Divider, d) ||
                !check(Base + HighSpeed, 0x83, 0) || !check(Base + Config, 3, 3))
                return false;
            // Existing LS/FS profile only. No guessed parent or retiming.
            unsigned high = (((h >> 8) & 7) + 1) * ((h & 63) + 1);
            unsigned low = (((l >> 6) & 7) + 1) * ((l & 63) + 1);
            uint64_t period = ((d & 31) + 1) * (high + low);
            return high >= 2 && low >= 2 && pin.sourceHz && pin.sourceHz <= period * 400000;
        }
        bool put(uint32_t off, uint32_t value) {
            if (!guard()) return false;
            dirty = true; // a reported failure does not prove nothing landed
            return io.write32(io.context, Base + off, value);
        }
        bool configured() const {
            return guard() && reg(Control, 0x3a) && reg(Address, 0xd4) &&
                reg(Length, 1) && reg(Auxiliary, 1) && reg(Count, 2);
        }
        bool byte(uint8_t index, uint8_t &out) {
            if (!configured() || !idle(0) || !put(Clear, 1) || !idle(0) ||
                !io.write8(io.context, Base + Data, index) ||
                !idle(1) || !configured() || !put(Start, 1)) return false;
            // Vendor mtk_i2c_transfer collapses the same-address pair to
            // WRRD and disables auto_restart: START=1, not MULTI_TRIG.
            const uint64_t began = io.nowNS(io.context);
            uint64_t last = began;
            for (unsigned n = 0; n <= 10000; ++n) {
                uint32_t status = 0;
                if (!guard() || !io.read32(io.context, Base + Status, status)) return false;
                const uint64_t at = io.nowNS(io.context);
                if (at < last || at - began > 50000000) return false;
                last = at;
                if (status) {
                    // Never acknowledge a foreign flag, ambiguous request or
                    // error. Only retire our exact stopped 1-byte completion.
                    return status == 1 && configured() && reg(Start, 0) &&
                        check(Base + Fifo, 31, 1) && reg(Status, 1) && put(Status, 1) &&
                        idle(1) && io.read8(io.context, Base + Data, out) && idle(0);
                }
                if (n == 10000 || at - began == 50000000) return false;
                io.delayUS(io.context, 5);
            }
            return false;
        }
        bool run(uint8_t &ctrl, uint8_t &pump) {
            if (!idle(0) || !timing()) return false;
            const uint32_t regs[] = {Control, Address, Length, Auxiliary, Count};
            // ACKERR + CLK_EXT + DIR_CHANGE + repeated START, no DMA.
            const uint32_t values[] = {0x3a, 0xd4, 1, 1, 2};
            uint32_t saved[5] = {};
            for (unsigned i = 0; i < 5; ++i)
                if (!io.read32(io.context, Base + regs[i], saved[i])) return false;
            if ((saved[0] & ~0x3eu) || (saved[0] & 0x28) != 0x28) return false;
            for (unsigned i = 0; i < 5; ++i)
                if (!idle(0) || !reg(regs[i], saved[i]) ||
                    !put(regs[i], values[i]) || !reg(regs[i], values[i])) return false;
            uint8_t id = 0;
            if (!byte(0x36, id)) return false;
            if (id == 0x49 && (!byte(0x2b, ctrl) || !byte(0x07, pump))) return false;
            if (!configured()) return false;
            for (unsigned i = 5; i-- > 0;)
                if (!idle(0) || !reg(regs[i], values[i]) ||
                    !put(regs[i], saved[i]) || !reg(regs[i], saved[i])) return false;
            if (!idle(0)) return false;
            dirty = false;
            return id == 0x49;
        }
    };

    bool status(Line line, const PLJ110ChargePortLease &port, const Key &key, uint64_t sequence,
                bool draining, uint8_t &ctrl, uint8_t &pump) {
        if (!line.current() || !ready() || active_ || !sequence || !port.owns(key.mode, key.epoch, key.ticket) ||
            (!draining && port.usbPriority())) return false;
        active_ = true;
        Transfer t = {line, io_, port, key, sequence, draining, {}, false};
        bool ok = false;
        uint8_t control = 0, enable = 0;
        if (io_.pin(io_.context, key, sequence, t.pin)) {
            ok = t.run(control, enable);
            if (!io_.finish(io_.context, t.pin, !t.dirty) || t.dirty) quarantined_ = true;
        }
        active_ = false;
        if (!ok || quarantined_ || !line.current()) return false;
        ctrl = control;
        pump = enable;
        return true;
    }

    const IO io_;
    bool active_ = false, quarantined_ = false;
};

#endif
