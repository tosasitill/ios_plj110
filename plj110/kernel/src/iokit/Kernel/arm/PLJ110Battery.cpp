/*
 * Built-in iOS battery bring-up service. Default: 100%, AC, not charging.
 * plj110battery=1: read-only PM6150 polling every 30 seconds; voltage-derived
 * SOC is an UNCALIBRATED estimate, not a replacement for the Linux QG algo.
 * See report.md for binary evidence, register provenance and integration.
 */
#if defined(ARM64_BOARD_CONFIG_PLJ110)
#include <device/device_types.h> /* io_buf_ptr_t for private OSKext headers */
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <pexpert/pexpert.h>
#include "PLJ110Board.h"
/* bsd/dev/plj110_spmi.c */
extern "C" int plj110_spmi_init(void);
extern "C" int plj110_spmi_read(unsigned sid, unsigned addr, uint8_t *out);
/* bsd/dev/plj110_i2c1.c: topaz battery bus (QUP0 SE1) */
extern "C" int plj110_i2c1_init(void);
extern "C" int plj110_cpufreq_max(void);    /* bsd/dev/plj110_cpufreq.c */
extern "C" int plj110_i2c1_read(uint8_t addr, uint8_t reg, uint8_t *buf, unsigned len);

class PLJ110Battery : public IOPMPowerSource {
	OSDeclareDefaultStructors(PLJ110Battery);
public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
private:
	IOWorkLoop *fLoop;
	IOTimerEventSource *fTimer;
	bool fTimerAdded, fRunning, fReal;
	int fLastMode;
	void putNumber(const char *key, UInt32 value);
	void putBool(const char *key, bool value);
	void publish(unsigned percent, unsigned mv, int ma, bool external,
	    bool capable, bool charging, bool full, bool measured, bool currentValid);
	void poll(void);
	bool pollTopaz(void);
	static void timerFired(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn stopPolling(OSObject *owner, void *, void *, void *, void *);
	static bool readWord(unsigned address, uint16_t *value);
	static unsigned estimatePercent(unsigned mv);
};
OSDefineMetaClassAndStructors(PLJ110Battery, IOPMPowerSource);

bool
PLJ110Battery::init(OSDictionary *dictionary)
{
	/* IOCatalogue calls init(dictionary). This XNU's IOPMPowerSource only
	 * overrides init(void): explicitly run it to allocate its PS dictionary
	 * and symbols, then copy the matching personality into the registry. */
	if (!IOPMPowerSource::init()) {
		return false;
	}
	fLoop = NULL;
	fTimer = NULL;
	fTimerAdded = fRunning = fReal = false;
	if (dictionary) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(dictionary);
		if (!it) {
			return false;
		}
		OSObject *object;
		bool ok = true;
		while ((object = it->getNextObject())) {
			const OSSymbol *key = OSDynamicCast(OSSymbol, object);
			if (!key || !setProperty(key, dictionary->getObject(key))) {
				ok = false;
				break;
			}
		}
		it->release();
		if (!ok) {
			return false;
		}
	}
	fLastMode = -1;
	return true;
}

void
PLJ110Battery::putNumber(const char *key, UInt32 value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (symbol && number) {
		setPSProperty(symbol, number);
	}
	OSSafeReleaseNULL(number);
	OSSafeReleaseNULL(symbol);
}

void
PLJ110Battery::putBool(const char *key, bool value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	if (symbol) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
		symbol->release();
	}
}

void
PLJ110Battery::publish(unsigned percent, unsigned mv, int ma, bool external,
    bool capable, bool charging, bool full, bool measured, bool currentValid)
{
	/* Use consistent mAh units (DT nominal=5020). powerd computes C*100/M. */
	const unsigned capacity = (5020u * percent + 50u) / 100u;
	setBatteryInstalled(true);
	setCurrentCapacity(capacity);
	setMaxCapacity(5020);
	setExternalConnected(external);
	setExternalChargeCapable(capable);
	setIsCharging(charging);
	setAtWarnLevel(false);
	/* An uncalibrated voltage curve must not assert a critical shutdown. */
	setAtCriticalLevel(false);
	setVoltage(mv);
	setAmperage(ma);
	setTimeRemaining(-1); /* Unknown; never publish zero minutes on error. */
	setCycleCount(0);     /* Placeholder: cycle learning is not implemented. */
	putBool("FullyCharged", full);
	putBool("AppleRawExternalConnected", external);
	putNumber("AppleRawCurrentCapacity", capacity);
	putNumber("AppleRawMaxCapacity", 5020);
	putNumber("DesignCapacity", 5020);
	putNumber("InstantAmperage", (UInt32)ma);
	/* iOS battery convention: centidegrees C; fixed 25 C, NOT measured. */
	putNumber("Temperature", 2500);
	putBool("PLJ110BatteryHardwareSampleValid", measured);
	putBool("PLJ110BatteryCurrentValid", currentValid);
	putBool("PLJ110BatterySOCEstimated", measured);
	putBool("PLJ110BatteryTemperatureEstimated", true);
	putBool("PLJ110BatteryFallback", !measured);
	putNumber("PLJ110BatteryPercent", percent);

	/* IOPMCopyBatteryInfo's per-source compatibility dictionary. */
	OSDictionary *legacy = OSDictionary::withCapacity(7);
	if (legacy) {
		const char *keys[] = {kIOBatteryCurrentChargeKey, kIOBatteryCapacityKey,
		    kIOBatteryVoltageKey, kIOBatteryAmperageKey, kIOBatteryCycleCountKey,
		    kIOBatteryFlagsKey};
		UInt32 values[] = {capacity, 5020, mv, (UInt32)ma, 0,
		    (UInt32)(kIOBatteryInstalled | (external ? kIOBatteryChargerConnect : 0) |
		    (charging ? kIOBatteryCharge : 0))};
		for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
			OSNumber *number = OSNumber::withNumber(values[i], 32);
			if (number) {
				legacy->setObject(keys[i], number);
				number->release();
			}
		}
		setLegacyIOBatteryInfo(legacy);
		legacy->release();
	}
	updateStatus(); /* Flush PS properties and send 0xe0024100 on change. */
	int mode = measured ? 1 : 0;
	if (mode != fLastMode) {
		IOLog("PLJ110 BATTERY: %s, %u%% %umV external=%d charging=%d\n",
		    measured ? "PM6150 / estimated SOC" : "static fallback",
		    percent, mv, external, charging);
		fLastMode = mode;
	}
}

/* Keep the proven single-byte observer command. Read two matching whole
 * words to reject most torn ADC samples without writing the QG HOLD bit.
 * This is a bounded consistency check, not a hardware snapshot guarantee. */
bool
PLJ110Battery::readWord(unsigned address, uint16_t *value)
{
	uint16_t previous = 0;
	for (unsigned attempt = 0; attempt < 4; ++attempt) {
		uint8_t lo, hi;
		if (plj110_spmi_read(0, address, &lo) ||
		    plj110_spmi_read(0, address + 1, &hi)) {
			return false;
		}
		uint16_t next = (uint16_t)((unsigned)lo | ((unsigned)hi << 8));
		if (attempt && next == previous) {
			*value = next;
			return true;
		}
		previous = next;
	}
	return false;
}

unsigned
PLJ110Battery::estimatePercent(unsigned mv)
{
	/* Generic single-cell curve, intentionally NOT advertised as QG SOC.
	 * Load sag, temperature, aging and charging introduce large errors. */
	static const unsigned volts[] = {3400, 3500, 3600, 3700, 3800, 3900,
	    4000, 4100, 4200, 4350};
	static const unsigned soc[] = {1, 5, 10, 20, 40, 60, 75, 85, 93, 100};
	if (mv <= volts[0]) {
		return soc[0];
	}
	for (unsigned i = 1; i < sizeof(volts) / sizeof(volts[0]); ++i) {
		if (mv < volts[i]) {
			return soc[i - 1] + (mv - volts[i - 1]) * (soc[i] - soc[i - 1]) /
			       (volts[i] - volts[i - 1]);
		}
	}
	return 100;
}

/*
 * topaz (MakrSas/topaz-woa TopazBattery gauge.c): SM5602 fuel gauge at 0x71
 * (16-bit little-endian words) and the bq25890-map charger at 0x6a, REG0B.
 * Read-only: nothing is written to either chip; charging runs in hardware.
 */
bool
PLJ110Battery::pollTopaz(void)
{
	uint8_t w[2], st = 0;
	uint16_t soc, volt, cur, full;
	if (plj110_i2c1_read(0x71, 0x05, w, 2)) {
		return false;
	}
	soc = (uint16_t)(w[0] | w[1] << 8);
	if (plj110_i2c1_read(0x71, 0x07, w, 2)) {
		return false;
	}
	volt = (uint16_t)(w[0] | w[1] << 8);
	if (plj110_i2c1_read(0x71, 0x08, w, 2)) {
		return false;
	}
	cur = (uint16_t)(w[0] | w[1] << 8);
	bool fullOk = plj110_i2c1_read(0x71, 0x62, w, 2) == 0;
	full = fullOk ? (uint16_t)(w[0] | w[1] << 8) : 0;
	bool chgOk = plj110_i2c1_read(0x6a, 0x0b, &st, 1) == 0;

	unsigned percent = (soc & 0x8000u) ? 0 : ((soc >> 8) & 0x7fu);
	unsigned mv = 1800u * (volt & 0x7fffu) / 19622u + 2700u;
	int ma = (int)((cur & 0x7fffu) * 1000u / 4088u * 2u);
	if (cur & 0x8000u) {
		ma = -ma;               /* bit 15: discharging */
	}
	unsigned fullMah = (full & 0x7fffu) * 1000u / 2048u;
	if (percent > 100 || mv < 2800 || mv > 4600) {
		return false;
	}
	unsigned vbus = (st >> 5) & 7u, chrg = (st >> 3) & 3u;
	bool external = chgOk && vbus >= 1 && vbus <= 6 && (st & 4u);
	bool charging = external && (chrg == 1 || chrg == 2);
	bool done = external && chrg == 3;
	publish(done ? 100 : percent, mv, ma, external, external, charging, done, true, true);
	static unsigned logs;
	if (logs++ % 20 == 0) {
		IOLog("PLJ110 BATTERY: topaz %u%% %umV %dmA full=%umAh chg=%#x external=%d charging=%d\n",
		    percent, mv, ma, fullMah, st, external, charging);
	}
	return true;
}

void
PLJ110Battery::poll(void)
{
	if (fReal && pollTopaz()) {
		return;
	}
	if (fReal) {
		publish(100, 4200, 0, true, true, false, true, false, false);
		return;
	}
	uint8_t type, present, usb, path, charger, error, temperature;
	uint16_t rawVoltage;
	bool valid = fReal &&
	    !plj110_spmi_read(0, 0x4804, &type) && type == 0x0d &&
	    !plj110_spmi_read(0, 0x4808, &present) && (present & 1u) &&
	    readWord(0x48c0, &rawVoltage) && rawVoltage != 0x8000 &&
	    !plj110_spmi_read(0, 0x1310, &usb) &&
	    !plj110_spmi_read(0, 0x110b, &path) &&
	    !plj110_spmi_read(0, 0x1006, &charger) &&
	    !plj110_spmi_read(0, 0x1007, &error) &&
	    !plj110_spmi_read(0, 0x100d, &temperature);
	unsigned mv = valid ? (unsigned)(((uint64_t)rawVoltage * 194637u) / 1000000u) : 0;
	/* Zero, reset, floating, or implausible data cannot become 0% battery. */
	valid = valid && mv >= 2800 && mv <= 4600;
	if (!valid) {
		publish(100, 4200, 0, true, true, false, true, false, false);
		return;
	}
	bool external = (usb & 0x10u) != 0;
	bool capable = external && (path & 0x10u) && (path & 1u) && !(path & 0x40u);
	unsigned state = charger & 7u;
	bool charging = capable && state >= 1 && state <= 4 &&
	    !(error & 2u) && !(temperature & 0x0cu);
	/* Inhibit (0) does not by itself establish full capacity. */
	bool full = external && state == 5 && !(error & 2u);
	int ma = 0;
	uint8_t subtype;
	uint16_t rawCurrent;
	bool currentValid = !plj110_spmi_read(0, 0x4805, &subtype) &&
	    (subtype == 3 || subtype == 4) && readWord(0x48c2, &rawCurrent) &&
	    rawCurrent != 0x8000;
	if (currentValid) {
		int signedRaw = (rawCurrent & 0x8000u) ? (int)rawCurrent - 65536 : (int)rawCurrent;
		/* Linux: negative=charging; IOPMPowerSource: positive=charging, mA. */
		ma = (int)(-((int64_t)signedRaw * (subtype == 3 ? 152588 : 305176)) / 1000000);
	}
	publish(full ? 100 : estimatePercent(mv), mv, ma, external, capable,
	    charging, full, true, currentValid);
}

void
PLJ110Battery::timerFired(OSObject *owner, IOTimerEventSource *sender)
{
	PLJ110Battery *self = OSDynamicCast(PLJ110Battery, owner);
	if (self && self->fRunning) {
		self->poll();
		sender->setTimeoutMS(10000);
	}
}

extern "C" bool PLJ110BatteryStart(void);
bool
PLJ110Battery::start(IOService *provider)
{
	if (plj110_board()) {
		bool ok = PLJ110BatteryStart();
		IOLog("PLJ110 BATTERY: sampler start=%d; static source suppressed\n", ok);
		return false;
	}

	if (!IOPMPowerSource::start(provider)) {
		return false;
	}
	/* MediaTek boards do not have Qualcomm cpufreq-hw or GENI I2C1. */
	bool qcom = plj110_board_qcom();
	if (qcom) {
		(void)plj110_cpufreq_max();
	}
	int real = 1;   /* topaz: real gauge by default; plj110battery=0 for the static fallback */
	(void)PE_parse_boot_argn("plj110battery", &real, sizeof(real));
	fReal = qcom && real == 1 && plj110_i2c1_init() == 0;
	/* Publish a complete source BEFORE registerService wakes powerd. */
	poll();
	if (fReal) {
		fLoop = IOWorkLoop::workLoop();
		fTimer = IOTimerEventSource::timerEventSource(this, &PLJ110Battery::timerFired);
		if (fLoop && fTimer && fLoop->addEventSource(fTimer) == kIOReturnSuccess) {
			fTimerAdded = true;
			fRunning = true;
			fTimer->setTimeoutMS(10000);
		} else {
			fReal = false;
			poll();
			IOLog("PLJ110 BATTERY: timer unavailable; static fallback\n");
		}
	}
	registerService();
	return true;
}

void
PLJ110Battery::stop(IOService *provider)
{
	if (fLoop && fTimerAdded) {
		/* Serialize against a running timer callback, including rearming. */
		(void)fLoop->runAction(&PLJ110Battery::stopPolling, this);
		fLoop->removeEventSource(fTimer);
		fTimerAdded = false;
	}
	IOPMPowerSource::stop(provider);
}

IOReturn
PLJ110Battery::stopPolling(OSObject *owner, void *, void *, void *, void *)
{
	PLJ110Battery *self = OSDynamicCast(PLJ110Battery, owner);
	if (!self) {
		return kIOReturnBadArgument;
	}
	self->fRunning = false;
	self->fTimer->cancelTimeout();
	self->fTimer->disable();
	return kIOReturnSuccess;
}

void
PLJ110Battery::free(void)
{
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fLoop);
	IOPMPowerSource::free();
}
#endif /* ARM64_BOARD_CONFIG_PLJ110 */
