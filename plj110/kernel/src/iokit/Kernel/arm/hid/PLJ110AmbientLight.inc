/* iOS 16 IOHIDFamily-1915.140.3 ALS service. No BLControl wait bypass.
 * 20H392 CoreBrightness -[BLControl startHIDSystemClient] at 0x1af0a53bc
 * explicitly matches Sensor/AmbientLight (0x20/0x41); copyEvent asks for
 * type 12 at 0x1af054fbc. Use that path, not an invented Apple class name.
 * MT6993 physical transport remains separate: publishing a HID service is
 * not evidence that SCP or automatic panel brightness works. */
#include "../PLJ110ALS.h"
#include <sys/errno.h>
#include "IOHIDEventServiceKeys_Private.h"
#include <libkern/c++/OSCollectionIterator.h>

class PLJ110AmbientLight : public IOHIDEventService {
	OSDeclareDefaultStructors(PLJ110AmbientLight);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Sensor; }
	UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Snsr_Light_AmbientLight; }
	UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0x6993; }
	UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return plj110_als_get_report_interval_us(); }
	IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching,
	    IOOptionBits options) APPLE_KEXT_OVERRIDE;
	IOHIDEvent *copyMatchingEvent(OSDictionary *matching) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	bool open(IOService *client, IOOptionBits options, void *context, Action action) APPLE_KEXT_OVERRIDE;
private:
	static void poll(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn configure(OSObject *owner, void *arg0, void *, void *, void *);
	static IOReturn rearmOpen(OSObject *owner, void *, void *, void *, void *);
	void removeTimer();
	IOTimerEventSource *fTimer;
	UInt32 fIntervalUs;
	uint64_t fSequence;
	uint32_t fLastLoggedLux;
	bool fIngressActive;
	bool fDataValid;
	bool fReplay;
	uint32_t fOpenCount;
	uint32_t fSetPropCount;
	struct plj110_als_status fStatus;
};
OSDefineMetaClassAndStructors(PLJ110AmbientLight, IOHIDEventService);

bool
PLJ110AmbientLight::start(IOService *provider)
{
	fTimer = NULL;
	fIngressActive = false;
	fLastLoggedLux = 0;
	fReplay = false;
	fOpenCount = 0;
	fSetPropCount = 0;
	/* Compact sensor mask: bit0 ALS, bit1 pressure, bit2 GPS. Explicit
	 * per-device arguments override it (including diagnostic mode). */
	int sensors = 0; int has_sensors;
	has_sensors = PE_parse_boot_argn("plj110s", &sensors, sizeof(sensors)) ? 1 : 0;
	int enabled = (sensors&1) ? 1 : 0;
	if (!PE_parse_boot_argn("plj110_als", &enabled, sizeof(enabled)) && !has_sensors)
		enabled = plj110_arg("plj110_als", 0);
	if (!plj110_early_is() || (enabled != 1 && enabled != 2 && enabled != 3)) return false;
	/* One token: 1=external ingress, 2=diagnostic, 3=native secure SCP. */
	int diagnostic = enabled == 2;
	bzero(&fStatus, sizeof(fStatus));
	fDataValid = false;
	fSequence = 0;
	fIntervalUs = getReportInterval();
	if (!IOHIDEventService::start(provider)) return false;
	if (plj110_als_init(diagnostic == 1)) return false;
	fIngressActive = true;
	fTimer = IOTimerEventSource::timerEventSource(this, &PLJ110AmbientLight::poll);
	if (!fTimer || _hidWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
		OSSafeReleaseNULL(fTimer);
		plj110_als_shutdown();
		fIngressActive = false;
		return false;
	}
	/* 319: SpringBoard also matches IONameMatch=als. This is still the
	 * Sensor/AmbientLight HID service, not a fake AppleALS user client. */
	setName("als");
	setProperty("Product", "PLJ110 Ambient Light Sensor");
	setProperty("PLJ110ALSBackend", diagnostic ? "diagnostic" : enabled == 3 ? "mtk-scp-native" : "mtk-scp-pending");
	setProperty("PLJ110ALSDataValid", kOSBooleanFalse);
	setProperty("PLJ110ALSDiagnostic", diagnostic == 1 ? kOSBooleanTrue : kOSBooleanFalse);
	setProperty("PLJ110ALSPhysicalTransportReady", kOSBooleanFalse);
	setProperty("PLJ110ALSOpenCount", (UInt32)0, 32);
	setProperty("PLJ110ALSSetPropCount", (UInt32)0, 32);
	if (enabled == 3 && plj110_als_start_transport()) {
		removeTimer();
		return false;
	}
	registerService();
	fTimer->setTimeoutUS(fIntervalUs);
	IOLog("PLJ110 ALS: HID registered name=als usage=0x20/0x41 interval=%u us mode=%s; real READY/ENABLE/DATA required\n",
	    fIntervalUs, diagnostic ? "diagnostic" : enabled == 3 ? "native SCP startup" : "MTK ingress waiting");
	return true;
}

void
PLJ110AmbientLight::removeTimer()
{
	if (fTimer) {
		fTimer->cancelTimeout();
		fTimer->disable();
		if (_hidWorkLoop) _hidWorkLoop->removeEventSource(fTimer);
		OSSafeReleaseNULL(fTimer);
	}
	if (fIngressActive) {
		plj110_als_shutdown();
		fIngressActive = false;
	}
}

void PLJ110AmbientLight::stop(IOService *provider)
{
	removeTimer();
	IOHIDEventService::stop(provider);
}

void PLJ110AmbientLight::free(void)
{
	removeTimer();
	IOHIDEventService::free();
}

IOHIDEvent *
PLJ110AmbientLight::copyEvent(IOHIDEventType type, IOHIDEvent *matching __unused,
    IOOptionBits options)
{
	if (type != kIOHIDEventTypeAmbientLightSensor) return NULL;
	struct plj110_als_sample sample;
	if (plj110_als_copy_sample(&sample)) return NULL;
	/* The SCP backend currently supplies calibrated lux only, not raw color
	 * channels or CCT. Leave them zero rather than synthesizing True Tone. */
	IOHIDEvent *event = IOHIDEvent::ambientLightSensorEvent(sample.host_time,
	    sample.lux, (UInt32)0, (UInt32)0, (UInt32)0, (UInt32)0, options);
	if (event) event->setSenderID(getRegistryEntryID());
	return event;
}

IOHIDEvent *
PLJ110AmbientLight::copyMatchingEvent(OSDictionary *matching)
{
	if (!matching) return NULL;
	OSNumber *type = OSDynamicCast(OSNumber, matching->getObject(kIOHIDMatchingEventTypeKey));
	if (!type || type->unsigned64BitValue() != kIOHIDEventTypeAmbientLightSensor) return NULL;
	return copyEvent(kIOHIDEventTypeAmbientLightSensor, NULL, 0);
}

void
PLJ110AmbientLight::poll(OSObject *owner, IOTimerEventSource *sender)
{
	PLJ110AmbientLight *self = (PLJ110AmbientLight *)owner;
	struct plj110_als_status status;
	plj110_als_copy_status(&status);
	if (status.stage != self->fStatus.stage || status.error != self->fStatus.error ||
	    status.control_enabled != self->fStatus.control_enabled || status.gain != self->fStatus.gain ||
	    status.firmware_ready != self->fStatus.firmware_ready || status.sensor_ready != self->fStatus.sensor_ready ||
	    status.power_requested != self->fStatus.power_requested || status.layout_valid != self->fStatus.layout_valid) {
		self->setProperty("PLJ110ALSStage", status.stage, 32);
		self->setProperty("PLJ110ALSLastErrno", (UInt32)status.error, 32);
		self->setProperty("PLJ110ALSGain", status.gain, 32);
		self->setProperty("PLJ110ALSLayoutValid", status.layout_valid ? kOSBooleanTrue : kOSBooleanFalse);
		self->setProperty("PLJ110ALSPowerRequested", status.power_requested ? kOSBooleanTrue : kOSBooleanFalse);
		self->setProperty("PLJ110ALSFirmwareReady", status.firmware_ready ? kOSBooleanTrue : kOSBooleanFalse);
		self->setProperty("PLJ110ALSSensorReady", status.sensor_ready ? kOSBooleanTrue : kOSBooleanFalse);
		self->setProperty("PLJ110ALSPhysicalTransportReady",
		    status.firmware_ready && status.sensor_ready && status.control_enabled && !status.error ? kOSBooleanTrue : kOSBooleanFalse);
	}
	self->fStatus = status;
	UInt32 appliedUs = self->getReportInterval();
	if (appliedUs != self->fIntervalUs) {
		self->fIntervalUs = appliedUs;
		self->setProperty(kIOHIDReportIntervalKey, appliedUs, 32);
	}
	struct plj110_als_sample sample;
	bool fresh = plj110_als_copy_sample(&sample) == 0;
	if (fresh != self->fDataValid) {
		self->fDataValid = fresh;
		self->setProperty("PLJ110ALSDataValid", fresh ? kOSBooleanTrue : kOSBooleanFalse);
		if (!fresh) self->removeProperty("PLJ110ALSLastLux");
		IOLog("PLJ110 ALS: sample %s\n", fresh ? "valid" : "invalid/stale");
	}
	if (!fresh) self->fReplay = false;
	/* Late subscriber (iOS 27 CB broadcaster / SpringBoard opens after
	 * the last SCP sample, steady light = no new sequence) must still
	 * see the current lux once; otherwise ambient stays 0 forever.
	 * Replay reuses the real snapshot/timestamp, like proximity. */
	if (fresh && (sample.sequence != self->fSequence || self->fReplay)) {
		IOHIDEvent *event = IOHIDEvent::ambientLightSensorEvent(sample.host_time,
		    sample.lux, (UInt32)0, (UInt32)0, (UInt32)0, (UInt32)0, 0);
		if (event) {
			bool replay = self->fReplay && sample.sequence == self->fSequence;
			self->fReplay = false;
			self->fSequence = sample.sequence;
			self->setProperty("PLJ110ALSLastLux", sample.lux, 32);
			self->setProperty("PLJ110ALSSequence", sample.sequence, 64);
			self->setProperty("PLJ110ALSBackend", sample.diagnostic ? "diagnostic" : "mtk-scp-data");
			self->dispatchEvent(event);
			event->release();
			/* Log the first dispatches, diagnostics, and coarse lux
			 * transitions (>=2x either way) so a USB log alone can prove
			 * the stream tracks real light changes; steady-state samples
			 * stay silent and remain visible via PLJ110ALSLastLux. */
			if (replay || sample.sequence <= 3 || sample.diagnostic ||
			    (self->fLastLoggedLux &&
			     (sample.lux >= self->fLastLoggedLux * 2 ||
			      sample.lux * 2 <= self->fLastLoggedLux))) {
				self->fLastLoggedLux = sample.lux;
				IOLog("PLJ110 ALS: dispatch seq=%llu lux=%u source=%s replay=%d\n",
				    sample.sequence, sample.lux, sample.diagnostic ? "DIAGNOSTIC" : "MTK", replay);
			}
		}
	}
	sender->setTimeoutUS(self->fIntervalUs);
}

IOReturn
PLJ110AmbientLight::configure(OSObject *owner, void *arg0, void *, void *, void *)
{
	PLJ110AmbientLight *self = (PLJ110AmbientLight *)owner;
	OSDictionary *properties = (OSDictionary *)arg0;
	/* Probe: iOS 27 CB may write keys beyond ReportInterval (calibration/
	 * enable). Log every key name+type (capped) instead of silently
	 * succeeding, so the next boot names the broadcaster contract. */
	self->fSetPropCount++;
	self->setProperty("PLJ110ALSSetPropCount", self->fSetPropCount, 32);
	if (self->fSetPropCount <= 24) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(properties);
		OSSymbol *k;
		while (it && (k = OSDynamicCast(OSSymbol, it->getNextObject())) != NULL) {
			OSObject *v = properties->getObject(k);
			OSNumber *num = OSDynamicCast(OSNumber, v);
			IOLog("PLJ110 ALS: setProperties %s = %s %llu\n", k->getCStringNoCopy(),
			    v ? v->getMetaClass()->getClassName() : "null",
			    num ? num->unsigned64BitValue() : 0);
		}
		OSSafeReleaseNULL(it);
	}
	OSObject *interval = properties->getObject(kIOHIDReportIntervalKey);
	if (interval) {
		OSNumber *number = OSDynamicCast(OSNumber, interval);
		if (!number) return kIOReturnBadArgument;
		uint64_t us = number->unsigned64BitValue();
		if (us < 20000 || us > 1000000) return kIOReturnBadArgument;
		int error = plj110_als_set_report_interval_us((UInt32)us);
		if (error == EBUSY) return kIOReturnBusy;
		if (error == ENXIO) return kIOReturnNotReady;
		if (error) return kIOReturnIOError;
		/* Native batch is committed only after the actual matching ACK.
		 * poll() adopts the applied cadence, not the queued request. */
		self->fIntervalUs = self->getReportInterval();
		self->setProperty(kIOHIDReportIntervalKey, self->fIntervalUs, 32);
		if (self->fTimer) self->fTimer->setTimeoutUS(self->fIntervalUs);
	}
	return kIOReturnSuccess;
}

IOReturn
PLJ110AmbientLight::setProperties(OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	if (!dict) return kIOReturnBadArgument;
	if (!_hidGate) return kIOReturnNotReady;
	return _hidGate->runAction(&PLJ110AmbientLight::configure, dict);
}

IOReturn
PLJ110AmbientLight::rearmOpen(OSObject *owner, void *, void *, void *, void *)
{
	PLJ110AmbientLight *self = (PLJ110AmbientLight *)owner;
	self->fReplay = true;
	self->fOpenCount++;
	self->setProperty("PLJ110ALSOpenCount", self->fOpenCount, 32);
	return kIOReturnSuccess;
}

bool
PLJ110AmbientLight::open(IOService *client, IOOptionBits options, void *context, Action action)
{
	bool opened = IOHIDEventService::open(client, options, context, action);
	/* Same latch discipline as proximity: base open released arbitration;
	 * next gated poll replays the still-valid snapshot to the new client
	 * (userclient state becomes Open only after this returns). */
	if (opened && _hidGate) (void)_hidGate->runAction(&PLJ110AmbientLight::rearmOpen);
	IOLog("PLJ110 ALS: open -> %d (replay armed)\n", opened);
	return opened;
}
