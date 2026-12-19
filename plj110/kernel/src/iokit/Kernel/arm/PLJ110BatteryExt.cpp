/* PLJ110 gauge bridge: no synthetic SOC, capacity, temperature or charger state.
 * Reference: hackios c84b4634 iokit/Kernel/hakios.battery.cpp (power source API).
 * Native sampling is deliberately separate from power management publication.
 */
#include <device/device_types.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include "PLJ110Board.h"
#include "PLJ110BatterySample.h"
#include "PLJ110ChargePortLease.h"
#include <kern/clock.h>
#include <pexpert/device_tree.h>
#include <kern/locks.h>
LCK_GRP_DECLARE(plj110_battery_guard_group, "plj110-battery-guard");
LCK_MTX_DECLARE(plj110_battery_guard_lock, &plj110_battery_guard_group);
static uint64_t guardSampleNS;
static int guardTemperature;
// Only a qualified physical owner may construct this one shared port. No
// instance or user API exists until that owner is independently available.
// Owner time is the same monotonic uptime-ms domain as this gauge sample.
static PLJ110ChargeFeedback::Reading guardInput, gaugeInput;
class PLJ110BatteryChargePort final : public PLJ110ChargePortLease {
    static void copy(const PLJ110ChargeFeedback::Reading &r) {
        lck_mtx_lock(&plj110_battery_guard_lock);
        guardInput = r;
        lck_mtx_unlock(&plj110_battery_guard_lock);
    }
public:
    PLJ110BatteryChargePort() : PLJ110ChargePortLease(copy) {}
};
static const char *plj110InputProtocol() {
    switch (gaugeInput.mode) {
        case PLJ110ChargePortMode::PD: return "PD";
        case PLJ110ChargePortMode::PPS: return "PPS";
        case PLJ110ChargePortMode::SuperVOOC: return "SUPERVOOC";
        case PLJ110ChargePortMode::UFCS: return "UFCS";
        default: return "unobserved";
    }
}
static uint64_t batteryNowNS(void) {
    uint64_t t, ns; clock_get_uptime(&t); absolutetime_to_nanoseconds(t, &ns); return ns;
}
extern "C" int PLJ110BatteryTorchTemperature(int *centi) {
    lck_mtx_lock(&plj110_battery_guard_lock);
    bool valid = guardSampleNS && batteryNowNS() - guardSampleNS <= 15000000000ULL;
    if (valid) *centi = guardTemperature;
    lck_mtx_unlock(&plj110_battery_guard_lock); return valid ? 0 : -1;
}
class PLJ110BatteryExt : public IOPMPowerSource {
    OSDeclareDefaultStructors(PLJ110BatteryExt);
public:
    void number(const char *key, uint64_t value, unsigned bits = 32) {
        const OSSymbol *s = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber(value, bits);
        if (s && n) setPSProperty(s, n);
        OSSafeReleaseNULL(s); OSSafeReleaseNULL(n);
    }
    void flag(const char *key, bool value) {
        const OSSymbol *s = OSSymbol::withCString(key);
        if (s) setPSProperty(s, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(s);
    }
    // Historical, timestamped sample only. Never feed these values into
    // the Apple charge state, safety policy, watchdog or contract renewal.
    void inputSample(const PLJ110ChargeFeedback::Reading &r) {
        number("PLJ110InputSampleProtocol", static_cast<uint8_t>(r.mode));
        number("PLJ110InputSampleUptimeMS", r.observed, 64);
        number("PLJ110InputSampleExpiresMS", r.expires, 64);
        number("PLJ110InputSampleMV", r.mv);
        number("PLJ110InputSampleMA", r.ma);
        number("PLJ110InputSampleMicrowatts", r.microwatts(), 64);
        flag("PLJ110InputSampleValid", r.mode != PLJ110ChargePortMode::None);
    }
    void invalidate(void) {
        // Invalid is not a measured unplug. Withdraw all live power claims;
        // the validity flag distinguishes this from a coherent disconnect.
        flag("PLJ110BatterySampleValid", false);
        inputSample({});
        number("PLJ110BatteryNetMicrowatts", 0);
        setExternalConnected(false); setExternalChargeCapable(false);
        flag("AppleRawExternalConnected", false);
        setIsCharging(false); flag("FullyCharged", false);
        setTimeRemaining(-1); updateStatus();
    }
    void report(const PLJ110BatterySample &b) {
        setBatteryInstalled(b.present != 0);
        setCurrentCapacity((uint32_t)b.percent); setMaxCapacity(100);
        setVoltage((uint32_t)b.voltage_mv); setAmperage(b.current_ma);
        setExternalConnected(b.external != 0);
        setExternalChargeCapable(b.charge_capable != 0);
        setIsCharging(b.external && b.charge_capable && b.status == 1);
        flag("FullyCharged", b.status == 4);
        flag("AppleRawExternalConnected", b.external != 0);
        flag("PLJ110BatterySampleValid", true);
        number("Temperature", (uint32_t)b.temperature_centi);
        number("InstantAmperage", (uint32_t)b.current_ma);
        // Same signed 32-bit convention as InstantAmperage; range checked.
        number("PLJ110BatteryNetMicrowatts", (uint32_t)(b.voltage_mv * b.current_ma));
        inputSample(gaugeInput);
        number("AppleRawCurrentCapacity", (uint32_t)b.remaining_mah);
        number("AppleRawMaxCapacity", (uint32_t)b.full_mah);
        number("NominalChargeCapacity", (uint32_t)b.full_mah);
        setCycleCount((uint32_t)b.cycles);
        setTimeRemaining(-1);
        setAtWarnLevel(false); setAtCriticalLevel(false);
        updateStatus();
    }
};
OSDefineMetaClassAndStructors(PLJ110BatteryExt, IOPMPowerSource);
static PLJ110BatteryExt *source;
/* Single native sampling worker owns this entrypoint, including invalidation. */
extern "C" int PLJ110BatteryReport(const PLJ110BatterySample *b, unsigned size) {
    if (!plj110_board() || !b || size != sizeof(*b) ||
        b->size != sizeof(*b) || b->version != 1) return -1;
    if (b->percent < 0 || b->percent > 100 || b->voltage_mv < 2000 ||
        b->voltage_mv > 6000 || b->current_ma < -30000 || b->current_ma > 30000 ||
        b->temperature_centi < -4000 || b->temperature_centi > 10000 ||
        b->present != 1 || b->external < 0 || b->external > 1 ||
        b->charge_capable < 0 || b->charge_capable > 1 ||
        b->status < 1 || b->status > 4 || b->remaining_mah < 0 ||
        b->full_mah <= 0 || b->full_mah > 20000 ||
        b->remaining_mah > b->full_mah || b->cycles < 0 ||
        (b->charge_capable && !b->external) ||
        (b->status == 1 && (!b->external || !b->charge_capable))) return -1;
    lck_mtx_lock(&plj110_battery_guard_lock);
    guardTemperature = b->temperature_centi; guardSampleNS = batteryNowNS();
    if (!b->external || !guardInput.valid(guardSampleNS / 1000000ULL)) guardInput = {};
    gaugeInput = guardInput;
    lck_mtx_unlock(&plj110_battery_guard_lock);
    if (!source) {
        IOService *provider = IOService::getPlatform();
        if (!provider) return -2;
        PLJ110BatteryExt *s = OSTypeAlloc(PLJ110BatteryExt);
        if (!s || !s->init()) { OSSafeReleaseNULL(s); return -2; }
        if (!s->attach(provider)) { s->release(); return -2; }
        if (!s->start(provider)) { s->detach(provider); s->release(); return -2; }
        s->setName("PLJ110BatteryExt");
        s->report(*b);
        source = s;
        s->registerService();
        IOLog("PLJ110 BATTERY: native source registered, SOC=%d%%\n", b->percent);
    } else source->report(*b);
    return 0;
}
extern "C" void PLJ110BatteryInvalidate(void) {
    lck_mtx_lock(&plj110_battery_guard_lock);
    guardSampleNS = 0;
    guardInput = gaugeInput = {};
    lck_mtx_unlock(&plj110_battery_guard_lock);
    if (!source) return;
    source->invalidate();
}

#include "PLJ110Gauge.inc"
#include "PLJ110MT6993EINT.h"
#include "PLJ110MT6379PMIF.inc"
#include "PLJ110SC8547DOwner.h"
#include "PLJ110ChargeWorker.inc"
#include "PLJ110MT6993EINTNative.inc"
#include "PLJ110PPSNativeBinding.inc"
