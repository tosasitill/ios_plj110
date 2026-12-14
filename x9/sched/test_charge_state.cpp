// Host-only substitutions. The real gaugePoll, X9BatteryReport, temperature
// guard and SweetX9Battery run in one translation unit; no hardware I/O.
#include "X9BatterySample.h"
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
static bool sweet_board_x9() { return true; }
static int x9_battery_guard_lock;
static void lck_mtx_lock(int *) {}
static void lck_mtx_unlock(int *) {}
static void clock_get_uptime(uint64_t *t) { *t = 1; }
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
    static OSNumber *withNumber(uint32_t, unsigned) { return new OSNumber; }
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
    void setPSProperty(const OSSymbol *, OSNumber *) {}
    void setPSProperty(const OSSymbol *key, bool b) {
        if (!strcmp(key->key, "X9BatterySampleValid")) valid = b;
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
static int X9PMIFAcquire() {
    assert(!locked);
    if (failLock) return -1;
    locked = true;
    return 0;
}
static void X9PMIFRelease() { assert(locked); locked = false; }
static bool chargerByte(unsigned reg, uint8_t *v) {
    const unsigned regs[] = {0x78, 0x114, 0x121, 0x78};
    assert(locked && reads < 4 && reg == regs[reads]);
    if (reads++ == failRead) return false;
    if (reg == 0x78) *v = (external != (torn && reads == 4)) ? 4 : 0;
    else if (reg == 0x114) *v = enabled ? 16 : 0;
    else *v = stage;
    return true;
}

#include "production.inc"

static void poll(bool valid, bool input, bool capable, bool charging, bool full = false) {
    logLine.clear();
    reads = 0;
    const int updates = source ? source->updates : 0;
    gaugePoll();
    assert(!locked && (!valid || reads == 4));
    assert(source && source->updates == updates + 1);
    assert(source->valid == valid);
    assert(source->raw == input && source->connected == input);
    assert(source->capable == capable && source->charging == charging && source->full == full);
    int temp;
    assert((X9BatteryTorchTemperature(&temp) == 0) == valid);
    if (valid) assert(source->current == ma && temp == 3685);
}
static void charging() { poll(true, true, true, true); }
static void invalid() { poll(false, false, false, false); }
static bool logged(const char *s) { return logLine.find(s) != std::string::npos; }

int main(int argc, char **argv) {
    assert(argc == 2);
    charging();
    if (!strcmp(argv[1], "read")) {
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
    } else assert(false);
    delete source;
}
