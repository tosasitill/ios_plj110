// Memory-only MT6379 parent regmap. No device, PMIF or boot code.
#include "PLJ110MT6379PDSink.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using Sink = PLJ110MT6379PDSink;
using P = Sink::Policy;
using PD = Sink::PD;
using R = Sink::Result;
using E = Sink::Error;

struct Device {
    PLJ110ChargePortLease port;
    Sink::Key key = {};
    Sink::Link link = {14, 2, 0, 0, true, true, true, true, false, false, false, 7, 10, 20, 500};
    P::Grant grant = {1, 1, 1000, 5000, 500, 5000, 500, 500, 40, 60, true, true, true};
    PD::Readback receipt = {};
    uint64_t now = 1, irqSerial = 0;
    unsigned reads = 0, writes = 0, triggers = 0, acks = 0, stopped = 0, proofs = 0;
    unsigned failedRead = ~0u, failedWrite = ~0u, preempt = ~0u, shortened = ~0u;
    bool live = false, quiet = true, pending = false, reenter = false, faultBeforeTX = false;
    bool raceOnRX = false, rejectTrigger = false, overrun = false;
    uint8_t reg[0x500] = {};
    P::Request last = {};
    Sink driver;
    Device() : driver(port, callbacks()) {
        port.setUsbPriority(false);
        reg[0] = 0x75;
        reg[0x400] = 0xcf; reg[0x401] = 0x29;
        reg[0x402] = 0x79; reg[0x403] = 0x63;
        reg[0x412] = 0xff; reg[0x413] = 0xff;
    }
    bool owns(Sink::Key k) const {
        return live && k.epoch == key.epoch && k.ticket == key.ticket &&
            port.owns(PLJ110ChargePortMode::PD, k.epoch, k.ticket);
    }
    Sink::Parent callbacks() {
        return {this, [](void *p) { return d(p).now; },
            [](void *p, Sink::Key k, Sink::Link &link) {
                auto &x = d(p); assert(!x.live);
                x.key = k; link = x.link; x.live = true;
                return true;
            },
            [](void *p, Sink::Key k) { return d(p).owns(k); },
            [](void *p, Sink::Key k, P::Grant &g) {
                auto &x = d(p); assert(x.owns(k)); g = x.grant; return true;
            },
            [](void *p, Sink::Key k, unsigned addr, uint8_t *bytes, unsigned n) {
                auto &x = d(p); assert(x.owns(k) && n <= 2);
                assert((!addr && n == 1) || (n == 2 && (addr == 0x400 ||
                    addr == 0x402 || addr == 0x410 || addr == 0x412 ||
                    (addr >= 0x430 && addr < 0x450 && !(addr & 1)))));
                ++x.reads;
                if (x.failedRead == addr) return -1;
                memcpy(bytes, x.reg + addr, n);
                if (x.raceOnRX && addr == 0x44e) x.reg[0x410] |= 0x40;
                return (int)n - (x.shortened == addr);
            },
            [](void *p, Sink::Key k, unsigned addr, const uint8_t *bytes, unsigned n,
               const P::Request *r) {
                auto &x = d(p);
                assert(x.owns(k) && !x.port.usbPriority() && n <= 2);
                ++x.writes;
                if (x.failedWrite == addr) return -1;
                if (x.preempt == addr) x.port.setUsbPriority(true);
                if (addr == 0x410) {
                    assert(!r && n == 2 && !bytes[1] && !(bytes[0] & ~0x74));
                    assert((x.reg[addr] & bytes[0]) == bytes[0]);
                    x.reg[addr] &= ~bytes[0];
                    x.acks++;
                } else {
                    assert(r && r->ticket == k.ticket && r->epoch == k.epoch);
                    assert(r->mv <= x.grant.ceilingMV && r->ma <= x.grant.ceilingMA);
                    if (addr == 0x450) {
                        assert(!x.pending && n == 1 && (bytes[0] == 0x20 || bytes[0] == 0x30));
                        if (x.rejectTrigger) return -1;
                        x.pending = true;
                        x.last = *r;
                        ++x.triggers;
                    } else {
                        assert((addr == 0x451 || addr == 0x453 || addr == 0x455 ||
                                addr == 0x457) && n == (addr == 0x457 ? 1u : 2u));
                        if (x.faultBeforeTX && addr == 0x457) x.reg[0x411] |= 2;
                        if (x.overrun && addr == 0x455) x.now += 8;
                        if (x.reenter) assert(x.driver.tick() == R::Reentered);
                    }
                    memcpy(x.reg + addr, bytes, n);
                }
                return (int)n - (x.shortened == addr);
            },
            [](void *p, Sink::Key k, PD::Readback &r) {
                auto &x = d(p); assert(x.owns(k)); ++x.proofs;
                r = x.receipt;
                return true;
            },
            [](void *p, Sink::Key k, P::End, P::Fence &f) {
                auto &x = d(p); assert(x.owns(k)); ++x.stopped;
                if (!x.quiet) return false;
                f = {k.epoch, k.ticket, x.now, x.now + 5, true};
                x.live = false;
                return true;
            }};
    }
    static Device &d(void *p) { return *static_cast<Device *>(p); }
    R attach() { return driver.attach(1, now, now + 10); }
    void latch(unsigned bits) {
        reg[0x410] |= (uint8_t)bits;
        reg[0x411] |= (uint8_t)(bits >> 8);
    }
    R irq(unsigned bits, unsigned completed = 0) {
        latch(bits);
        if (bits & 0x70) pending = false;
        ++now;
        return driver.service({key, ++irqSerial, now, now + 8, completed});
    }
    void source(unsigned id = 0, bool fixed = false) {
        const uint8_t bytes[] = {11, 0, 0xa1, 0x21, 0x32, 0x90, 0x01, 0,
                                 0x0a, 0x21, 0x76, 0xc0};
        memcpy(reg + 0x430, bytes, sizeof(bytes));
        reg[0x433] |= (uint8_t)(id << 1);
        if (fixed) { reg[0x430] = 7; reg[0x433] &= ~0x20; reg[0x433] |= 0x10; }
        if (link.revision == 1) reg[0x432] = 0x61;
    }
    void control(unsigned type, unsigned id) {
        reg[0x430] = 3; reg[0x431] = 0;
        reg[0x432] = (uint8_t)((link.revision == 1 ? 0x60 : 0xa0) | type);
        reg[0x433] = (uint8_t)(1 | (id << 1));
    }
    void start() {
        assert(attach() == R::Pending);
        source();
        assert(irq(4) == R::Pending && triggers == 1 && !proofs);
    }
    void confirm(PD::Kind kind, unsigned transaction, unsigned position) {
        // Independent owner observation, not a copy of the submitted request.
        receipt = {1, now + 1, 500, transaction, position, 5000, 500, kind, true, true};
    }
};

static void success() {
    Device x;
    x.latch(0x8000); // unrelated vendor interrupt is never W1C'd
    x.start();
    const uint8_t expected[] = {0x20, 6, 0x82, 0x10, 0x0a, 0xf4, 1, 0x20};
    assert(!memcmp(x.reg + 0x450, expected, sizeof(expected)));
    assert(x.acks == 1 && x.reg[0x411] == 0x80);
    x.source(); assert(x.irq(4) == R::Pending && x.triggers == 1); // exact duplicate
    x.control(3, 1);
    assert(x.irq(0x44, 1) == R::Pending && x.acks == 3 && !x.proofs);
    x.control(6, 2); x.confirm(PD::PPS, 1, 2);
    assert(x.irq(4) == R::PPS && x.proofs == 1 && x.driver.nextWakeMS() == 42);
    x.now = 42;
    assert(x.driver.tick() == R::Pending && x.triggers == 2 && x.reg[0x453] == 0x12);
    assert(x.last.action == P::Action::RefreshPPS);
    assert(x.irq(0x40, 2) == R::Pending);
    x.control(3, 3); assert(x.irq(4) == R::Pending);
    x.control(6, 4); x.confirm(PD::PPS, 2, 2);
    assert(x.irq(4) == R::PPS);
    assert(x.driver.detach(x.key) == R::Off && !x.port.busy());
}
static void fallback() {
    Device x; x.start(); x.control(4, 1);
    assert(x.irq(0x44, 1) == R::Pending && x.triggers == 2 && !x.proofs);
    const uint8_t expected[] = {0x20, 6, 0x82, 0x12, 0x32, 0xc8, 0, 0x10};
    assert(!memcmp(x.reg + 0x450, expected, sizeof(expected)));
    x.control(3, 2); assert(x.irq(0x44, 2) == R::Pending);
    x.control(6, 3); x.confirm(PD::Fixed, 2, 1);
    assert(x.irq(4) == R::Fixed && x.driver.cancel() == R::Off);

    Device y; y.link.revision = 1; y.link.nextRX = 7; y.link.nextTX = 7;
    assert(y.attach() == R::Pending); y.source(7, true);
    assert(y.irq(4) == R::Pending && y.reg[0x450] == 0x30 &&
           y.reg[0x452] == 0x42 && y.reg[0x453] == 0x1e);
    y.control(3, 0); assert(y.irq(0x44, 1) == R::Pending);
    y.control(6, 1); y.confirm(PD::Fixed, 1, 1);
    assert(y.irq(4) == R::Fixed && y.driver.cancel() == R::Off);
}
static void errors() {
    for (int i = 0; i < 9; ++i) {
        Device x;
        if (i == 0) x.link.sid = 13;
        if (i == 1) x.link.pmifP = false;
        if (i == 2) x.link.exclusiveIRQ = false;
        if (i == 3) x.reg[0] = 0x74;
        if (i == 4) x.reg[0x401] = 0;
        if (i == 5) x.reg[0x402] = 0;
        if (i == 6) x.reg[0x412] = 0;
        if (i == 7) x.latch(0x40);
        if (i == 8) x.link.protectedSink = false;
        assert(x.attach() == R::Off && !x.triggers && !x.writes && !x.port.busy());
        if (i < 3) assert(!x.reads);
    }
    for (int i = 0; i < 12; ++i) {
        Device x; assert(x.attach() == R::Pending); x.source();
        if (i == 0) x.reg[0x430] = 31;
        if (i == 1) x.reg[0x430] = 255;
        if (i == 2) x.reg[0x431] = 1; // SOP'
        if (i == 3) x.reg[0x433] |= 128;
        if (i == 4) x.reg[0x433] &= ~1;
        if (i == 5) x.reg[0x432] &= ~32;
        if (i == 6) x.reg[0x438] |= 128; // reserved PPS bit
        if (i == 7) x.reg[0x433] |= 2;
        if (i == 8) x.control(13, 0);
        if (i == 9) x.control(12, 0);
        if (i == 10) x.raceOnRX = true;
        if (i == 11) x.reg[0x430] = 2;
        assert(x.irq(4) == R::Off && !x.triggers && !x.acks);
    }
    for (unsigned reg : {0x410u, 0x412u, 0x430u, 0x438u, 0x44eu}) {
        Device x; assert(x.attach() == R::Pending); x.source();
        x.failedRead = reg;
        assert(x.irq(4) == R::Off && !x.acks && !x.triggers);
    }
    for (unsigned reg : {0x410u, 0x451u, 0x453u, 0x455u, 0x457u, 0x450u}) {
        Device x; assert(x.attach() == R::Pending); x.source();
        x.failedWrite = reg;
        assert(x.irq(4) == R::Off && !x.triggers && x.stopped == 1);
    }
    for (unsigned bits : {8u, 0x200u, 0x400u, 0x800u, 0x50u, 0x60u, 0x70u}) {
        Device x; x.start();
        assert(x.irq(bits | 4, 1) == R::Off && x.acks == 1 && !x.proofs);
    }
    for (unsigned bits : {16u, 32u}) {
        Device x; x.start();
        assert(x.irq(bits | 4, 1) == R::Off && x.acks == 2 && !x.proofs);
        assert(x.reg[0x410] == 4 && x.driver.error() == (bits == 16 ? E::Failed : E::Discarded));
    }
}
static void boundaries() {
    PLJ110ChargePortLease p; Sink none(p, {});
    assert(none.attach(1, 1, 20) == R::Off);
    for (int i = 0; i < 7; ++i) {
        Device x; assert(x.attach() == R::Pending); x.source();
        if (i == 0) x.preempt = 0x451;
        if (i == 1) x.faultBeforeTX = true;
        if (i == 2) x.shortened = 0x457;
        if (i == 3) x.shortened = 0x44c;
        if (i == 4) x.rejectTrigger = true;
        if (i == 5) x.grant.protectedPath = false;
        if (i == 6) x.reenter = true;
        R result = x.irq(4);
        assert(!x.triggers && (result == R::Off || result == R::Draining));
        if (result == R::Draining) {
            x.reenter = false;
            assert(x.driver.tick() == R::Off);
        }
    }
    Device x; x.start(); assert(x.irq(0x40, 2) == R::Off && x.acks == 1);
    Device expired; expired.start(); expired.now = 9;
    assert(expired.driver.tick() == R::Off && !expired.proofs);
    Device quiet; quiet.start(); quiet.quiet = false;
    assert(quiet.driver.detach(quiet.key) == R::Draining && quiet.port.busy());
    quiet.quiet = true; assert(quiet.driver.tick() == R::Off && !quiet.port.busy());
    Device y; y.start(); y.control(3, 1); assert(y.irq(0x44, 1) == R::Pending);
    y.control(6, 2); y.confirm(PD::PPS, 1, 2); ++y.receipt.mv;
    assert(y.irq(4) == R::Off && y.proofs == 1);
}
static void staleAndLongFrames() {
    Device longFrame;
    assert(longFrame.attach() == R::Pending);
    longFrame.source();
    auto *rx = longFrame.reg + 0x430;
    rx[0] = 31; rx[3] = 0x71; // full seven PDOs, PPS in slot 7
    memcpy(rx + 28, rx + 8, 4);
    for (unsigned i = 8; i < 28; i += 4) {
        rx[i] = rx[i+1] = rx[i+2] = 0; rx[i+3] = 0x80;
    }
    assert(longFrame.irq(4) == R::Pending && longFrame.last.position == 7);
    assert(longFrame.reg[0x457] == 0x70 && longFrame.driver.cancel() == R::Off);

    Device limited;
    assert(limited.attach() == R::Pending); limited.source();
    limited.reg[0x43b] |= 8; // PDP required, do not treat as an unrestricted APDO
    assert(limited.irq(4) == R::Pending && limited.last.action == P::Action::Fixed);
    assert(limited.driver.cancel() == R::Off);

    Device conflict; conflict.start(); conflict.source();
    conflict.reg[0x438]--;
    assert(conflict.irq(4) == R::Off && conflict.acks == 1 && conflict.triggers == 1);
    Device late; late.start(); late.now = 8;
    assert(late.irq(0x40, 1) == R::Off && late.driver.error() == E::Time && late.acks == 1);
    Device slow; slow.overrun = true; assert(slow.attach() == R::Pending); slow.source();
    assert(slow.irq(4) == R::Off && !slow.triggers);
    for (int i = 0; i < 5; ++i) {
        Device x; x.start(); x.latch(0x40);
        Sink::IRQ irq = {x.key, 2, x.now, x.now + 1, 1};
        if (i == 0) ++irq.key.epoch;
        if (i == 1) ++irq.key.ticket;
        if (i == 2) --irq.serial;
        if (i == 3) ++irq.observed;
        if (i == 4) --irq.expires;
        assert(x.driver.service(irq) == R::Off && x.acks == 1);
    }
}
int main() {
    staleAndLongFrames();
    success();
    fallback();
    errors();
    boundaries();
    std::puts("MT6379 regmap -> TCPCI SOP -> PD/PPS sink callbacks: OK");
}
