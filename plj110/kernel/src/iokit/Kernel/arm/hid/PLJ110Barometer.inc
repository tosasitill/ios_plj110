/* Native iOS 16 pressure delivery through the existing esuc HID queue.
 * 20H392 locationd callback 0x1004aaa0c tests type31, reads field0x1f0000,
 * converts to CLMotionTypePressure without rescaling. No Apple binary patch.
 * Do NOT publish availability until a real PRESSURE DATA record arrives,
 * except explicitly labelled plj110_baro=2 diagnostics. */
#include "../PLJ110Barometer.h"
#include <sys/errno.h>
#include "IOHIDEventServiceKeys_Private.h"

class PLJ110Barometer : public IOHIDEventService {
	OSDeclareDefaultStructors(PLJ110Barometer);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Sensor; }
	UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Snsr_Environmental_AtmosphericPressure; }
	UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0x6996; }
	UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return plj110_baro_get_report_interval_us(); }
	IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching,
	    IOOptionBits options) APPLE_KEXT_OVERRIDE;
	IOHIDEvent *copyMatchingEvent(OSDictionary *matching) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
private:
	static void poll(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn configure(OSObject *owner, void *arg0, void *, void *, void *);
	void removeTimer();
	IOTimerEventSource *fTimer;
	UInt32 fIntervalUs;
	uint64_t fSequence;
	bool fIngressActive;
	bool fDataValid;
	bool fPublished;
	int32_t fTransportError;
	uint32_t fControlPending;
	bool fControlEnabled;
};
OSDefineMetaClassAndStructors(PLJ110Barometer, IOHIDEventService);

bool
PLJ110Barometer::start(IOService *provider)
{
	int gb = 0; PE_parse_boot_argn("plj110s", &gb, sizeof(gb));
	int enabled = (gb&2) ? 1 : 0;
	PE_parse_boot_argn("plj110_baro", &enabled, sizeof(enabled));
	if (!plj110_early_is() || (enabled != 1 && enabled != 2)) return false;
	/* One token fits the existing 607-byte boot line: 1=MTK, 2=diagnostic. */
	int diagnostic = enabled == 2;
	fIntervalUs = getReportInterval();
	if (!IOHIDEventService::start(provider)) return false;
	if (plj110_baro_init(diagnostic == 1)) return false;
	fIntervalUs = getReportInterval();
	fIngressActive = true;
	fTransportError = 0; fControlPending = 0; fControlEnabled = false;
	fTimer = IOTimerEventSource::timerEventSource(this, &PLJ110Barometer::poll);
	if (!fTimer || _hidWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
		OSSafeReleaseNULL(fTimer);
		plj110_baro_shutdown();
		fIngressActive = false;
		return false;
	}
	setProperty("PLJ110BaroBackend", diagnostic == 1 ? "diagnostic" : "mtk-scp-pending");
	setProperty("PLJ110BaroDataValid", kOSBooleanFalse);
	setProperty("PLJ110BaroDiagnostic", diagnostic == 1 ? kOSBooleanTrue : kOSBooleanFalse);
	setProperty("PLJ110BaroPhysicalTransportReady", kOSBooleanFalse);
	setProperty("PLJ110BaroTransportErrno", (UInt64)0, 32);
	setProperty("PLJ110BaroControlPending", (UInt64)0, 32);
	setProperty("PLJ110BaroSCPControlEnabled", kOSBooleanFalse);
	struct plj110_scp_handoff layout;
	bool qualified = plj110_baro_copy_scp_handoff(&layout) == 0;
	setProperty("PLJ110SCPLiveLayoutQualified", qualified ? kOSBooleanTrue : kOSBooleanFalse);
	if (qualified) {
		setProperty("PLJ110SCPDumpBytes", layout.dump_size, 32);
		setProperty("PLJ110SCPRegionInfoSource", "TF-A GET_REGION_INFO; not SRAM+4");
	}
	if (diagnostic) { registerService(); fPublished = true; }
	fTimer->setTimeoutUS(fIntervalUs);
	IOLog("PLJ110 BARO: HID initialized usage=0x20/0x31 interval=%u us mode=%s; waiting for SCP PRESSURE DATA (no physical enable)\n",
	    fIntervalUs, diagnostic == 1 ? "diagnostic" : "MTK ingress waiting");
	return true;
}

void
PLJ110Barometer::removeTimer()
{
	if (fTimer) {
		fTimer->cancelTimeout();
		fTimer->disable();
		if (_hidWorkLoop) _hidWorkLoop->removeEventSource(fTimer);
		OSSafeReleaseNULL(fTimer);
	}
	if (fIngressActive) {
		plj110_baro_shutdown();
		fIngressActive = false;
	}
}

void PLJ110Barometer::stop(IOService *provider)
{
	removeTimer();
	IOHIDEventService::stop(provider);
}

void PLJ110Barometer::free(void)
{
	removeTimer();
	IOHIDEventService::free();
}

IOHIDEvent *
PLJ110Barometer::copyEvent(IOHIDEventType type, IOHIDEvent *matching __unused,
    IOOptionBits options)
{
	if (type != kIOHIDEventTypeAtmosphericPressure) return NULL;
	struct plj110_baro_sample sample;
	if (plj110_baro_copy_sample(&sample)) return NULL;
	/* Level is signed 16.16 kPa, not Pa and not integer hPa. */
	IOHIDEvent *event = IOHIDEvent::atmosphericPressureEvent(sample.host_time,
	    (IOFixed)sample.pressure_kpa_q16, (UInt32)sample.sequence, options);
	if (event) event->setSenderID(getRegistryEntryID());
	return event;
}

IOHIDEvent *
PLJ110Barometer::copyMatchingEvent(OSDictionary *matching)
{
	if (!matching) return NULL;
	OSNumber *type = OSDynamicCast(OSNumber, matching->getObject(kIOHIDMatchingEventTypeKey));
	if (!type || type->unsigned64BitValue() != kIOHIDEventTypeAtmosphericPressure) return NULL;
	return copyEvent(kIOHIDEventTypeAtmosphericPressure, NULL, 0);
}

void
PLJ110Barometer::poll(OSObject *owner, IOTimerEventSource *sender)
{
	PLJ110Barometer *self = (PLJ110Barometer *)owner;
	/* No reply callback is needed to expire a lost LIST/ENABLE. Control ACK
	 * state is metadata only and never publishes availability or pressure. */
	plj110_baro_transport_status transport;
	plj110_baro_copy_transport_status(&transport);
	uint32_t pending = transport.list_pending | (transport.enable_pending << 1);
	if (pending != self->fControlPending) {
		self->fControlPending = pending;
		self->setProperty("PLJ110BaroControlPending", pending, 32);
	}
	if ((transport.control_enabled != 0) != self->fControlEnabled) {
		self->fControlEnabled = transport.control_enabled != 0;
		self->setProperty("PLJ110BaroSCPControlEnabled", self->fControlEnabled ? kOSBooleanTrue : kOSBooleanFalse);
	}
	if (transport.last_errno != self->fTransportError) {
		self->fTransportError = transport.last_errno;
		self->setProperty("PLJ110BaroTransportErrno", (UInt32)transport.last_errno, 32);
		if (transport.last_errno) {
			self->setProperty("PLJ110BaroPhysicalTransportReady", kOSBooleanFalse);
			self->removeProperty("PLJ110BaroLastPressureQ16");
			self->setProperty("PLJ110BaroBackend", "mtk-scp-quarantine");
			IOLog("PLJ110 BARO: control transaction quarantined errno=%d; reset/drain required (not hardware off)\n", transport.last_errno);
		} else self->setProperty("PLJ110BaroBackend", "mtk-scp-pending");
	}
	UInt32 appliedUs = self->getReportInterval();
	if (appliedUs != self->fIntervalUs) {
		self->fIntervalUs = appliedUs;
		self->setProperty(kIOHIDReportIntervalKey, appliedUs, 32);
	}
	struct plj110_baro_sample sample;
	bool fresh = plj110_baro_copy_sample(&sample) == 0;
	if (fresh && !self->fPublished) {
		self->fPublished = true; self->registerService();
	}
	if (fresh != self->fDataValid) {
		self->fDataValid = fresh;
		self->setProperty("PLJ110BaroDataValid", fresh ? kOSBooleanTrue : kOSBooleanFalse);
		if (!fresh) {
			self->removeProperty("PLJ110BaroLastPressureQ16");
			self->setProperty("PLJ110BaroPhysicalTransportReady", kOSBooleanFalse);
		}
		IOLog("PLJ110 BARO: sample %s\n", fresh ? "valid" : "invalid/stale");
	}
	if (fresh && sample.sequence != self->fSequence) {
		IOHIDEvent *event = IOHIDEvent::atmosphericPressureEvent(sample.host_time,
		    (IOFixed)sample.pressure_kpa_q16, (UInt32)sample.sequence, 0);
		if (event) {
			self->fSequence = sample.sequence;
			self->setProperty("PLJ110BaroLastPressureQ16", sample.pressure_kpa_q16, 32);
			self->setProperty("PLJ110BaroSequence", sample.sequence, 64);
			self->setProperty("PLJ110BaroPhysicalTransportReady", sample.diagnostic ? kOSBooleanFalse : kOSBooleanTrue);
			self->setProperty("PLJ110BaroBackend", sample.diagnostic ? "diagnostic" : "mtk-scp-data");
			self->dispatchEvent(event);
			event->release();
			/* Log first dispatch and diagnostics, not every physical sample. */
			if (sample.sequence == 1 || sample.diagnostic)
				IOLog("PLJ110 BARO: dispatch seq=%llu pressure_q16=%u source=%s\n",
				    sample.sequence, sample.pressure_kpa_q16, sample.diagnostic ? "DIAGNOSTIC" : "MTK");
		}
	}
	sender->setTimeoutUS(self->fIntervalUs);
}

IOReturn
PLJ110Barometer::configure(OSObject *owner, void *arg0, void *, void *, void *)
{
	PLJ110Barometer *self = (PLJ110Barometer *)owner;
	OSDictionary *properties = (OSDictionary *)arg0;
	OSObject *interval = properties->getObject(kIOHIDReportIntervalKey);
	if (interval) {
		OSNumber *number = OSDynamicCast(OSNumber, interval);
		if (!number) return kIOReturnBadArgument;
		uint64_t us = number->unsigned64BitValue();
		if (us < 20000 || us > 1000000) return kIOReturnBadArgument;
		int error = plj110_baro_set_report_interval_us((UInt32)us);
		if (error == ENOTSUP) return kIOReturnUnsupported;
		if (error == EBUSY) return kIOReturnBusy;
		if (error) return kIOReturnNotReady;
		self->fIntervalUs = (UInt32)us;
		self->setProperty(kIOHIDReportIntervalKey, self->fIntervalUs, 32);
		if (self->fTimer) self->fTimer->setTimeoutUS(self->fIntervalUs);
	}
	return kIOReturnSuccess;
}

IOReturn
PLJ110Barometer::setProperties(OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	if (!dict) return kIOReturnBadArgument;
	if (!_hidGate) return kIOReturnNotReady;
	return _hidGate->runAction(&PLJ110Barometer::configure, dict);
}
