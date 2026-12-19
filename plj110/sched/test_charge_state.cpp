// Host-only substitutions. The real gaugePoll, PLJ110BatteryReport, temperature
// guard and PLJ110Battery run in one translation unit; no hardware I/O.
#include "PLJ110BatterySample.h"
#include "PLJ110ChargePortLease.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

static std::string logLine;
static void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void IOLog(const char *format, ...) {
    char line[256];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    logLine = line;
}
static bool plj110Board = true;
static bool plj110_board() { return plj110Board; }
static int plj110_battery_guard_lock;
static void lck_mtx_lock(int *) {}
static void lck_mtx_unlock(int *) {}
static uint64_t uptimeNS = 1;
static void clock_get_uptime(uint64_t *t) { *t = uptimeNS; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
#define OSDeclareDefaultStructors(T)
#define OSDefineMetaClassAndStructors(T, Base)
#define OSTypeAlloc(T) new T
#define OSSafeReleaseNULL(p) do { delete (p); (p) = nullptr; } while (0)
constexpr bool kOSBooleanTrue = true, kOSBooleanFalse = false;
struct OSSymbol {
    const char *key;
    static const OSSymbol *withCString(const char *s) { return new OSSymbol{s}; }
};
struct OSNumber {
    uint64_t value;
    static OSNumber *withNumber(uint64_t v, unsigned) { return new OSNumber{v}; }
};
struct IOService {
    static IOService *getPlatform() { static IOService provider; return &provider; }
    bool init() { return true; }
    bool attach(IOService *) { return true; }
    bool start(IOService *) { return true; }
    void detach(IOService *) {}
    void release() { assert(false); }
    void setName(const char *) {}
    void registerService() {}
};
struct IOPMPowerSource : IOService {
    bool valid{}, raw{}, connected{}, capable{}, charging{}, full{};
    int current{}, updates{};
    bool inputValid{};
    uint64_t inputPower{}, inputMode{};
    int32_t netPower{};
    void setPSProperty(const OSSymbol *key, OSNumber *v) {
        if (!strcmp(key->key, "PLJ110InputSampleMicrowatts")) inputPower = v->value;
        if (!strcmp(key->key, "PLJ110InputSampleProtocol")) inputMode = v->value;
        if (!strcmp(key->key, "PLJ110BatteryNetMicrowatts")) netPower = int32_t(v->value);
    }
    void setPSProperty(const OSSymbol *key, bool b) {
        if (!strcmp(key->key, "PLJ110BatterySampleValid")) valid = b;
        if (!strcmp(key->key, "PLJ110InputSampleValid")) inputValid = b;
        if (!strcmp(key->key, "AppleRawExternalConnected")) raw = b;
        if (!strcmp(key->key, "FullyCharged")) full = b;
    }
    void setExternalConnected(bool b) { connected = b; }
    void setExternalChargeCapable(bool b) { capable = b; }
    void setIsCharging(bool b) { charging = b; }
    void setAmperage(int v) { current = v; }
    void updateStatus() { ++updates; }
    void setBatteryInstalled(bool) {}
    void setCurrentCapacity(int) {}
    void setMaxCapacity(int) {}
    void setVoltage(int) {}
    void setTimeRemaining(int) {}
    void setCycleCount(int) {}
    void setAtWarnLevel(bool) {}
    void setAtCriticalLevel(bool) {}
};

static unsigned gaugeType = 0x4231, sampleCount;
static int ma = 484, soc = 62, stage = 4, reads, failRead = -1;
static bool external = true, enabled = true, torn, failLock, failGauge, locked;
static bool gaugeWord(uint8_t reg, uint16_t *v) {
    if (failGauge) return false;
    switch (reg) {
        case 0x2c: *v = soc; break;
        case 0x08: *v = 4068; break;
        case 0x0c: *v = static_cast<uint16_t>(ma); break;
        case 0x06: *v = 3100; break;
        case 0x10: *v = 3100; break;
        case 0x12: *v = 5000; break;
        case 0x2a: *v = 83; break;
        default: assert(false);
    }
    return true;
}
static bool failSecondLock;
static int PLJ110PMIFAcquire() {
    assert(!locked);
    if (failLock || (failSecondLock && reads == 4)) return -1;
    locked = true;
    return 0;
}
static void PLJ110PMIFRelease() { assert(locked); locked = false; }
static bool mockChargerByte(unsigned reg, uint8_t *v) {
    const unsigned regs[] = {0x78, 0x114, 0x121, 0x78};
    assert(locked && reads < 4 && reg == regs[reads]);
    if (reads++ == failRead) return false;
    if (reg == 0x78) *v = (external != (torn && reads == 4)) ? 4 : 0;
    else if (reg == 0x114) *v = enabled ? 16 : 0;
    else *v = stage;
    return true;
}

// Simulate only SWINF2 responses. Assert every address/command including
// read direction, slave ID, byte count and valid retirement, not just output.
static int optIn, tcReads, failTc = -1, tornTc = -1;
static unsigned gaugePMIF = 1, swinf, data;
static bool pmifEnabled = true, timeout;
static uint8_t mt[0x500];
extern "C" int plj110_arg(const char *key, int fallback) {
    assert(!strcmp(key, "plj110_tcpc_ro") && fallback == 0);
    return optIn;
}
static void IODelay(int) {}
static uint32_t gr(unsigned base, unsigned offset) {
    assert(locked && base == gaugePMIF);
    switch (offset) {
        case 0: return pmifEnabled;
        case 0x8a8: return swinf;
        case 0x894: assert(swinf == 12); return data;
        default: assert(false);
    }
}
static void gw(unsigned base, unsigned offset, uint32_t word) {
    assert(locked && base == gaugePMIF);
    if (offset == 0x8a4) {
        assert(swinf == 12 && word == 1);
        swinf = 0;
        return;
    }
    assert(offset == 0x880 && !swinf && (word >> 16) == 0xce00);
    const unsigned reg = word & 0xffff;
    if (reads < 4) {
        uint8_t value = 0;
        swinf = mockChargerByte(reg, &value) ? 12 : (1u << 18);
        data = value;
        return;
    }
    assert(optIn == 1);
    const unsigned sequence[] = {0, 0x400, 0x401, 0x402, 0x403,
        0x41a, 0x41d, 0x49f, 0x41f, 0x410, 0x411,
        0x41a, 0x41d, 0x49f, 0x41f, 0x410, 0x411};
    assert(tcReads < 17 && sequence[tcReads] == reg);
    data = mt[reg] ^ (tcReads == tornTc);
    swinf = (tcReads++ == failTc) ? (timeout ? 0 : (1u << 18)) : 12;
}

#include "production.inc"

static void poll(bool valid, bool input, bool capable, bool charging, bool full = false) {
    logLine.clear();
    reads = 0;
    tcReads = 0;
    swinf = 0; // independent input session for each poll
    const int updates = source ? source->updates : 0;
    gaugePoll();
    assert(!locked && (!valid || reads == 4));
    assert(source && source->updates == updates + 1);
    assert(source->valid == valid);
    assert(source->netPower == (valid ? 4068 * ma : 0));
    assert(source->raw == input && source->connected == input);
    assert(source->capable == capable && source->charging == charging && source->full == full);
    int temp;
    assert((PLJ110BatteryTorchTemperature(&temp) == 0) == valid);
    if (valid) assert(source->current == ma && temp == 3685);
}
static void charging() { poll(true, true, true, true); }
static void invalid() { poll(false, false, false, false); }
static bool logged(const char *s) { return logLine.find(s) != std::string::npos; }

int main(int argc, char **argv) {
    assert(argc == 2);
    charging();
    assert(!source->inputValid && !source->inputPower && !source->inputMode);
    if (!strcmp(argv[1], "read")) {
        uptimeNS = 10000000;
        guardInput = {PLJ110ChargePortMode::PPS, 9, 11, 4980, 355};
        ma = -120; charging();
        assert(source->inputValid && source->inputPower == 1767900 && source->inputMode == 2);
        assert(source->netPower == -488160 && logged("contract=PPS"));
        uptimeNS = 11000000; charging();
        assert(!source->inputValid && !source->inputPower && logged("contract=unobserved"));
        guardInput = {PLJ110ChargePortMode::UFCS, 10, 14, 4980, 355};
        external = false; poll(true, false, false, false);
        assert(!source->inputValid && !source->inputPower);
        external = true; ma = 484; charging(); assert(!source->inputMode);
        guardInput = {PLJ110ChargePortMode::SuperVOOC, 11, 14, 4980, 355};
        failGauge = true; invalid();
        assert(!source->inputValid && !source->inputPower);
        failGauge = false;
        for (int i = 0; i < 4; ++i) {
            failRead = i; invalid();
            failRead = -1; charging();
        }
        torn = true; invalid();
        torn = false; charging();
        failGauge = true; invalid();
    } else if (!strcmp(argv[1], "lock")) {
        failLock = true; invalid(); assert(reads == 0);
        failLock = false; charging();
    } else if (!strcmp(argv[1], "telemetry")) {
        assert(logged("pmic_stage=4") && logged("net=in") && logged("contract=unobserved"));
        charging(); assert(logLine.empty());
        ma = -390; charging();
        assert(logged("-390mA") && logged("status=1") && logged("net=out"));
        ma = 0; charging(); assert(logged("net=zero"));
        stage = 5; charging(); assert(logged("pmic_stage=5"));
        failGauge = true; invalid(); assert(logged("invalid") && logged("gauge"));
        invalid(); assert(logLine.empty());
        failGauge = false; charging(); assert(logged("contract=unobserved"));
    } else if (!strcmp(argv[1], "states")) {
        for (stage = 0; stage <= 6; ++stage) charging();
        stage = 7; poll(true, true, true, false, true);
        stage = 8; poll(true, true, false, false);
        stage = 15; poll(true, false, false, false);
        stage = 4; enabled = false; poll(true, true, false, false);
        external = false; enabled = true; poll(true, false, false, false);
    } else if (!strcmp(argv[1], "reject")) {
        stage = 7; poll(true, true, true, false, true);
        for (stage = 9; stage <= 14; ++stage) invalid();
        stage = 4; charging();
        soc = 101; invalid(); soc = 62; charging();
    } else {
        assert(tcReads == 0); // off by default
        optIn = 1;
        mt[0] = 0x75;
        mt[0x400] = 0xcf; mt[0x401] = 0x29; mt[0x402] = 0x79; mt[0x403] = 0x63;
        mt[0x41a] = 0x0a; mt[0x41d] = 0x01; mt[0x49f] = 0x20;
        if (!strcmp(argv[1], "port")) {
            charging(); assert(logged("state=sink-cc1") && tcReads == 17);
            charging(); assert(logLine.empty());
            mt[0x41d] = 0x08; charging(); assert(logged("state=sink-cc2"));
            mt[0x41a] = 0x40; charging(); assert(logged("state=other-role"));
            mt[0x41d] |= 0x10; charging(); assert(logged("state=sink-cc2"));
            mt[0x41d] |= 0x20; charging(); assert(logged("state=changing"));
            mt[0x41d] = 0x11; mt[0x410] = 4; charging();
            assert(logged("alert=0004") && logged("contract=unobserved"));
            mt[0x41d] = 0x15; charging(); assert(logged("state=other-role"));
            mt[0x41d] = 0; charging(); assert(logged("state=inconsistent"));
            mt[0x49f] = 2; external = false; poll(true, false, false, false);
            assert(logged("state=open"));
        } else if (!strcmp(argv[1], "parent")) {
            mt[0] = 0x74; charging(); assert(tcReads == 1 && logged("id-mismatch"));
            mt[0] = 0x75; charging(); assert(tcReads == 0);
        } else if (!strcmp(argv[1], "vid")) {
            mt[0x401] = 0; charging(); assert(tcReads == 3 && logged("id-mismatch"));
        } else if (!strcmp(argv[1], "pid")) {
            mt[0x402] = 0x20; charging(); assert(tcReads == 5 && logged("id-mismatch"));
        } else if (!strcmp(argv[1], "disabled")) {
            optIn = 2; charging(); assert(tcReads == 0);
            optIn = 1; plj110Board = false; assert(plj110TcpcObserve(true, false) == PLJ110PortOff);
            plj110Board = true; gaugeType = 0x0421; assert(plj110TcpcObserve(true, false) == PLJ110PortOff);
            assert(tcReads == 0);
        } else if (!strcmp(argv[1], "bus")) {
            pmifEnabled = false; charging(); assert(!tcReads && logged("unavailable"));
        } else if (!strcmp(argv[1], "timeout")) {
            timeout = true; failTc = 8; charging();
            assert(tcReads == 9 && logged("read-error"));
            failTc = -1; charging(); assert(tcReads == 0);
        } else if (!strcmp(argv[1], "lock2")) {
            failSecondLock = true; charging(); assert(!tcReads && logged("unavailable"));
        } else if (!strcmp(argv[1], "unstable")) {
            for (tornTc = 11; tornTc < 17; ++tornTc) {
                charging(); assert(logged("state=changing"));
                int i = tornTc; tornTc = -1; charging(); assert(logged("state=sink-cc1"));
                tornTc = i;
            }
        } else if (!strcmp(argv[1], "invalid")) {
            mt[0x49f] = 0; charging(); assert(logged("state=inconsistent"));
            mt[0x49f] = 0x22; charging(); assert(logged("state=inconsistent"));
            mt[0x49f] = 0x20; charging(); assert(logged("state=sink-cc1"));
            failRead = 1; invalid(); assert(tcReads == 0);
            failRead = -1; charging(); assert(logged("state=sink-cc1"));
            failTc = 16; charging();
            assert(logged("read-error") && !logged("sink-cc1") && tcReads == 17);
        } else if (!strcmp(argv[1], "fault")) {
            mt[0x41f] = 0x04; charging(); assert(logged("state=fault"));
            mt[0x41f] = 0; mt[0x49f] = 0x24; charging(); assert(logged("state=fault"));
            mt[0x49f] = 0x20; mt[0x411] = 2; charging(); assert(logged("state=fault"));
        } else if (!strcmp(argv[1], "allowlist")) {
            uint8_t value;
            for (unsigned reg : {0x23u, 0x30u, 0x34u, 0x50u, 0x98u, 0x100u, 0x400u, ~0u})
                assert(!plj110TcpcRead(reg, &value));
            assert(!tcReads);
        } else assert(false);
    }
    delete source;
}
