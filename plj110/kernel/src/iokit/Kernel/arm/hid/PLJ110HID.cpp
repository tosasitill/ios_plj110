/*
 * PLJ110: HID event services for the iOS userland (backboardd's HID event
 * system).
 *
 * backboardd watches for IOService objects with HIDServiceSupport = true,
 * opens them with IOServiceOpen type 'esuc' (IOHIDEventServiceUserClient,
 * compiled here from IOHIDFamily-1915.140.3, the version the iOS 16.7
 * userland ships) and reads serialized IOHIDEvents from the user client's
 * shared queue. This file has the minimal IOHIDEventService base class and
 * services:
 *
 *   PLJ110HIDButtons  consumer-control keys (power, volume, home)
 *   PLJ110HIDTouch    the built-in touch screen (digitizer collections)
 *   PLJ110AmbientLight  opt-in native ALS HID (MTK ingress / diagnostics)
 *
 * Hardware drivers feed them through the C entry points plj110_hid_key()
 * and plj110_hid_touch(). Boot-arg plj110hidtest=N (seconds) presses Home
 * every N seconds, to test the event path without input hardware.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>

#include "IOHIDEventService.h"
#include "IOHIDEventServiceUserClient.h"
#include "IOHIDEvent.h"
#include "IOHIDKeys.h"
#include "IOHIDPrivateKeys.h"
#include "IOHIDUsageTables.h"
#include "../PLJ110DisplayGeometry.h"

extern "C" uint64_t mach_absolute_time(void);
extern "C" int plj110_early_is(void);
extern "C" int plj110_arg(const char *name, int def);

/* One open client: the user client and its event callback. */
class IOHIDEventServiceClient : public OSObject {
	OSDeclareDefaultStructors(IOHIDEventServiceClient);
public:
	bool                       initClient() { return OSObject::init(); }
	IOService                 *client;
	void                      *context;
	IOHIDEventService::Action  action;
};
OSDefineMetaClassAndStructors(IOHIDEventServiceClient, OSObject);

#define super IOService
OSDefineMetaClassAndStructors(IOHIDEventService, IOService);

bool
IOHIDEventService::start(IOService *provider)
{
	if (!super::start(provider)) {
		return false;
	}
	_clientLock = IOLockAlloc();
	_clients = OSArray::withCapacity(2);
	_hidWorkLoop = getWorkLoop();
	/* free() owns this reference even when another allocation fails. Do not
	 * publish a borrowed workloop to the cleanup path before retaining it. */
	if (_hidWorkLoop) {
		_hidWorkLoop->retain();
	}
	if (!_clientLock || !_clients || !_hidWorkLoop) {
		return false;
	}
	_hidGate = IOCommandGate::commandGate(this);
	if (!_hidGate || _hidWorkLoop->addEventSource(_hidGate) != kIOReturnSuccess) {
		return false;
	}

	OSString *transport = getTransport();
	OSString *product = getProduct();
	setProperty(kIOHIDTransportKey, transport);
	setProperty(kIOHIDProductKey, product);
	setProperty(kIOHIDManufacturerKey, "PLJ110");
	setProperty(kIOHIDVendorIDKey, getVendorID(), 32);
	setProperty(kIOHIDProductIDKey, getProductID(), 32);
	setProperty(kIOHIDLocationIDKey, (unsigned long long)getProductID(), 32);
	setProperty(kIOHIDReportIntervalKey, getReportInterval(), 32);
	setProperty(kIOHIDPrimaryUsagePageKey, getPrimaryUsagePage(), 32);
	setProperty(kIOHIDPrimaryUsageKey, getPrimaryUsage(), 32);
	setProperty(kIOHIDBuiltInKey, kOSBooleanTrue);
	OSSafeReleaseNULL(transport);
	OSSafeReleaseNULL(product);

	OSDictionary *pair = OSDictionary::withCapacity(2);
	OSArray *pairs = OSArray::withCapacity(1);
	OSNumber *page = OSNumber::withNumber(getPrimaryUsagePage(), 32);
	OSNumber *usage = OSNumber::withNumber(getPrimaryUsage(), 32);
	if (pair && pairs && page && usage) {
		pair->setObject(kIOHIDDeviceUsagePageKey, page);
		pair->setObject(kIOHIDDeviceUsageKey, usage);
		pairs->setObject(pair);
		setProperty(kIOHIDDeviceUsagePairsKey, pairs);
	}
	OSSafeReleaseNULL(pair);
	OSSafeReleaseNULL(pairs);
	OSSafeReleaseNULL(page);
	OSSafeReleaseNULL(usage);

	/* What IOHIDFamily's "IOHIDEventServiceUserClient" personality merges in. */
	setProperty("HIDServiceSupport", kOSBooleanTrue);
	setProperty("IOUserClientClass", "IOHIDEventServiceUserClient");
	return true;
}

void
IOHIDEventService::free(void)
{
	if (_hidGate && _hidWorkLoop) {
		_hidWorkLoop->removeEventSource(_hidGate);
	}
	OSSafeReleaseNULL(_hidGate);
	OSSafeReleaseNULL(_hidWorkLoop);
	OSSafeReleaseNULL(_clients);
	if (_clientLock) {
		IOLockFree(_clientLock);
		_clientLock = NULL;
	}
	super::free();
}

bool
IOHIDEventService::open(IOService *client, IOOptionBits options, void *context, Action action)
{
	IOHIDEventServiceClient *data = OSTypeAlloc(IOHIDEventServiceClient);
	bool ok = false;

	if (data && data->initClient()) {
		data->client = client;
		data->context = context;
		data->action = action;
		ok = super::open(client, options, data);
	}
	OSSafeReleaseNULL(data);
	IOLog("PLJ110 HID: %s open by %s -> %d\n", getName(), client ? client->getName() : "?", ok);
	return ok;
}

void
IOHIDEventService::close(IOService *forClient, IOOptionBits options)
{
	super::close(forClient, options);
}

bool
IOHIDEventService::handleOpen(IOService *client, IOOptionBits options __unused, void *argument)
{
	IOHIDEventServiceClient *data = OSDynamicCast(IOHIDEventServiceClient, (OSObject *)argument);
	bool ok = false;

	if (!data) {
		return false;
	}
	IOLockLock(_clientLock);
	if (!handleIsOpenLocked(client)) {
		/* Copy on write: dispatchEvent iterates a snapshot without the lock. */
		OSArray *next = OSArray::withCapacity(_clients->getCount() + 1);
		bool copied = next != NULL;
		for (unsigned int i = 0; copied && i < _clients->getCount(); i++) {
			IOHIDEventServiceClient *old = (IOHIDEventServiceClient *)_clients->getObject(i);
			/* A close must succeed even if its compacting allocation fails.
			 * Drop those inactive slots on the next successful open/close. */
			if (old->client && !next->setObject(old)) {
				copied = false;
			}
		}
		if (copied && next->setObject(data)) {
			_clients->release();
			_clients = next;
			ok = true;
		} else {
			OSSafeReleaseNULL(next);
		}
	}
	IOLockUnlock(_clientLock);
	return ok;
}

void
IOHIDEventService::handleClose(IOService *client, IOOptionBits options __unused)
{
	IOLockLock(_clientLock);
	/* Cancel registration without allocating. A retained dispatch snapshot
	 * may still contain this slot, so it must be marked inactive as well.
	 * Failure to allocate the compact array must not leave a phantom open
	 * after IOHIDEventServiceUserClient has already committed state Close. */
	for (unsigned int i = 0; i < _clients->getCount(); i++) {
		IOHIDEventServiceClient *data = (IOHIDEventServiceClient *)_clients->getObject(i);
		if (data->client == client) {
			data->client = NULL;
			data->context = NULL;
			data->action = NULL;
		}
	}
	OSArray *next = OSArray::withCapacity(_clients->getCount());
	if (next) {
		for (unsigned int i = 0; i < _clients->getCount(); i++) {
			IOHIDEventServiceClient *data = (IOHIDEventServiceClient *)_clients->getObject(i);
			if (data->client) {
				next->setObject(data);
			}
		}
		_clients->release();
		_clients = next;
	}
	IOLockUnlock(_clientLock);
}

bool
IOHIDEventService::handleIsOpenLocked(const IOService *client) const
{
	for (unsigned int i = 0; i < _clients->getCount(); i++) {
		IOHIDEventServiceClient *data = (IOHIDEventServiceClient *)_clients->getObject(i);
		if (data->client && (client == NULL || data->client == client)) {
			return true;
		}
	}
	return false;
}

bool
IOHIDEventService::handleIsOpen(const IOService *client) const
{
	IOLockLock(_clientLock);
	bool open = handleIsOpenLocked(client);
	IOLockUnlock(_clientLock);
	return open;
}

void
IOHIDEventService::dispatchEvent(IOHIDEvent *event, IOOptionBits options)
{
	OSArray *clients;

	event->setSenderID(getRegistryEntryID());
	IOLockLock(_clientLock);
	clients = _clients;
	clients->retain();
	IOLockUnlock(_clientLock);

	for (unsigned int i = 0; i < clients->getCount(); i++) {
		IOHIDEventServiceClient *data = (IOHIDEventServiceClient *)clients->getObject(i);
		/* Registration fields can be cancelled by close while this array
		 * snapshot remains alive. Capture them under the same lock, retain
		 * the callback target locally, then invoke without holding the lock. */
		IOLockLock(_clientLock);
		IOService *client = data->client;
		Action action = data->action;
		void *context = data->context;
		if (client) {
			client->retain();
		}
		IOLockUnlock(_clientLock);
		if (client && action) {
			(*action)(client, this, context, event, options);
		}
		OSSafeReleaseNULL(client);
	}
	clients->release();
}

IOHIDEvent *
IOHIDEventService::copyEvent(IOHIDEventType type __unused, IOHIDEvent *matching __unused, IOOptionBits options __unused)
{
	return NULL;
}

IOHIDEvent *
IOHIDEventService::copyMatchingEvent(OSDictionary *matching __unused)
{
	return NULL;
}

IOReturn
IOHIDEventService::setElementValue(UInt32 usagePage __unused, UInt32 usage __unused, UInt32 value __unused)
{
	return kIOReturnUnsupported;
}

IOReturn
IOHIDEventService::setProperties(OSObject *properties)
{
	/* The event system pushes its settings here; nothing to configure. */
	return OSDynamicCast(OSDictionary, properties) ? kIOReturnSuccess : kIOReturnBadArgument;
}

UInt32
IOHIDEventService::getPrimaryUsagePage()
{
	return 0;
}

UInt32
IOHIDEventService::getPrimaryUsage()
{
	return 0;
}

OSString *
IOHIDEventService::getTransport()
{
	return OSString::withCString("SPU");
}

OSString *
IOHIDEventService::getProduct()
{
	return OSString::withCString(getName());
}

UInt32
IOHIDEventService::getVendorID()
{
	return 0x05ac;
}

UInt32
IOHIDEventService::getProductID()
{
	return 0;
}

UInt32
IOHIDEventService::getReportInterval()
{
	return 10000;	/* us */
}

IOReturn
IOHIDEventService::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	IOUserClient *client;

	if (type != kIOHIDEventServiceUserClientType) {
		IOLog("PLJ110 HID: %s user client type 0x%x unsupported\n", getName(), (unsigned)type);
		return super::newUserClient(owningTask, securityID, type, properties, handler);
	}
	client = OSTypeAlloc(IOHIDEventServiceUserClient);
	if (!client) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, type)) {
		client->release();
		IOLog("PLJ110 HID: %s user client init refused\n", getName());
		return kIOReturnBadArgument;
	}
	if (!client->attach(this)) {
		client->release();
		return kIOReturnUnsupported;
	}
	if (!client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnUnsupported;
	}
	*handler = client;
	return kIOReturnSuccess;
}

/*
 * Buttons. iOS takes the side/volume/home buttons as consumer-control
 * keyboard events (AppleM68Buttons publishes the same usage pair).
 */
class PLJ110HIDButtons : public IOHIDEventService {
	OSDeclareDefaultStructors(PLJ110HIDButtons);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void key(UInt32 usage, bool down);
protected:
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Consumer; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Csmr_ConsumerControl; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 1; }
private:
	static void testFired(OSObject *owner, IOTimerEventSource *sender);
	IOTimerEventSource *fTest;
	UInt32 fTestSecs;
	UInt32 fTestCount;
};
OSDefineMetaClassAndStructors(PLJ110HIDButtons, IOHIDEventService);

/*
 * Touch screen: digitizer collection events with finger children,
 * coordinates normalized to 0..1 like IOHIDEventDriver produces for
 * absolute digitizers.
 */
#define PLJ110_TOUCH_FINGERS 10
/*
 * Contacts that start this close to a panel edge (pixels, ~3 mm) carry
 * kIOHIDDigitizerEventFromEdgeTip for their whole life, as Apple's touch
 * firmware reports them. UIKit derives UITouch's edge type from that bit
 * (_UIEventHIDTouchEdgeTypeForHIDEvent); without it there is no home or
 * app-switcher gesture.
 */
#define PLJ110_TOUCH_EDGE_PX 48
class PLJ110HIDTouch : public IOHIDEventService {
	OSDeclareDefaultStructors(PLJ110HIDTouch);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void touch(int finger, bool down, int x, int y);
protected:
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Digitizer; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Dig_TouchScreen; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 2; }
private:
	IOLock *fLock;
	int fLogicalW, fLogicalH, fOffX, fOffY;
 int fPanelW,fPanelH;
	bool fPLJ110Fill;
	bool fDown[PLJ110_TOUCH_FINGERS];
	bool fEdge[PLJ110_TOUCH_FINGERS];
	IOFixed fX[PLJ110_TOUCH_FINGERS];
	IOFixed fY[PLJ110_TOUCH_FINGERS];
};
OSDefineMetaClassAndStructors(PLJ110HIDTouch, IOHIDEventService);

static PLJ110HIDButtons *gPLJ110Buttons;
static PLJ110HIDTouch *gPLJ110Touch;

bool
PLJ110HIDButtons::start(IOService *provider)
{
	if (!IOHIDEventService::start(provider)) {
		return false;
	}
	if (PE_parse_boot_argn("plj110hidtest", &fTestSecs, sizeof(fTestSecs)) && fTestSecs) {
		fTest = IOTimerEventSource::timerEventSource(this, &PLJ110HIDButtons::testFired);
		if (fTest && _hidWorkLoop->addEventSource(fTest) == kIOReturnSuccess) {
			fTest->setTimeoutMS(fTestSecs * 1000);
		}
	}
	gPLJ110Buttons = this;
	registerService();
	IOLog("PLJ110 HID: buttons registered (test every %u s)\n", fTestSecs);
	return true;
}

void
PLJ110HIDButtons::key(UInt32 usage, bool down)
{
	IOHIDEvent *event = IOHIDEvent::keyboardEvent(mach_absolute_time(), kHIDPage_Consumer, usage, down);

	if (event) {
		IOLog("PLJ110 HID: key 0x%x %s (%u clients)\n", (unsigned)usage, down ? "down" : "up",
		    _clients ? _clients->getCount() : 0);
		dispatchEvent(event);
		event->release();
	}
}

void
PLJ110HIDButtons::testFired(OSObject *owner, IOTimerEventSource *sender)
{
	PLJ110HIDButtons *self = (PLJ110HIDButtons *)owner;

	/*
	 * Home (Menu) press, then the release 100 ms later; Setup's "Hello"
	 * screen waits for it. Even counts press, odd counts release.
	 */
	bool press = (self->fTestCount & 1) == 0;
	self->key(kHIDUsage_Csmr_Menu, press);
	if (++self->fTestCount < 60) {
		sender->setTimeoutMS(press ? 100 : self->fTestSecs * 1000);
	}
}

bool
PLJ110HIDTouch::start(IOService *provider)
{
	fLock = IOLockAlloc();
	if (!fLock || !IOHIDEventService::start(provider)) {
		return false;
	}
	int native = 0;
	PE_parse_boot_argn("plj110fb_native", &native, sizeof(native));
	fPLJ110Fill = false;
	fLogicalW = native ? 1080 : 1125;
	fLogicalH = native ? 2400 : 2436;
	fOffX = ((fLogicalW - 1080) / 2) & ~3;           /* as PLJ110Framebuffer.cpp */
	fOffY = (fLogicalH - 2400) / 2;
 fPanelW=1080;fPanelH=2400;
 if(plj110_early_is()) {
  /* Same geometry and board default as AppleCLCD; plj110_fill=0 disables both. */
  fPanelW=PLJ110_PANEL_W;fPanelH=PLJ110_PANEL_H;
  fPLJ110Fill=plj110_arg("plj110_fill",0)==1;
  fLogicalW=fPLJ110Fill?PLJ110_CANVAS_W:PLJ110_D22_CANVAS_W;
  fLogicalH=fPLJ110Fill?PLJ110_CANVAS_H:PLJ110_D22_CANVAS_H;
  fOffX=fPLJ110Fill?0:((fLogicalW-fPanelW)/2)&~3;
  fOffY=fPLJ110Fill?0:(fLogicalH-fPanelH)/2;
  IOLog("PLJ110 HID: panel 1256x2760 -> display %dx%d offset %d,%d\n",fLogicalW,fLogicalH,fOffX,fOffY);
  if(fPLJ110Fill)IOLog("PLJ110 HID FILL: layout=%u(%s) %ux%u -> %ux%u;normalized\n",
   plj110_fill_layout_get(),plj110_fill_layout_get()==PLJ110_FILL_LAYOUT_CENTER?"point":"stretch",
   PLJ110_PANEL_W,PLJ110_PANEL_H,PLJ110_CANVAS_W,PLJ110_CANVAS_H);
 }
	/* The digitizer covers the main display (backboardd maps it 1:1). */
	setProperty("DisplayIntegrated", kOSBooleanTrue);
	setProperty("SurfaceWidth", (unsigned long long)(68 << 16), 32);	/* mm, 16.16 */
	setProperty("SurfaceHeight", (unsigned long long)(151 << 16), 32);
	gPLJ110Touch = this;
	registerService();
	IOLog("PLJ110 HID: touch registered\n");
	return true;
}

void
PLJ110HIDTouch::touch(int finger, bool down, int x, int y)
{
	uint64_t now = mach_absolute_time();
	IOHIDEvent *collection;
	bool any = false;

	if (finger < 0 || finger >= PLJ110_TOUCH_FINGERS) {
		return;
	}
	x = x < 0 ? 0 : (x >= fPanelW ? fPanelW-1 : x);
	y = y < 0 ? 0 : (y >= fPanelH ? fPanelH-1 : y);

	IOLockLock(fLock);
	bool was = fDown[finger];
	/* Panel pixels -> the presented 1125x2436 display (PLJ110Framebuffer.cpp). */
	const bool point = fPLJ110Fill && plj110_fill_layout_get() == PLJ110_FILL_LAYOUT_CENTER;
	IOFixed nx = point ? plj110_center_normalized(x, PLJ110_FILL_CENTER_X, PLJ110_CANVAS_W) :
	    fPLJ110Fill ? plj110_fill_normalized(x, fPanelW) :
	    (IOFixed)(((int64_t)(x + fOffX) * 65536) / fLogicalW);
	IOFixed ny = point ? plj110_center_normalized(y, PLJ110_FILL_CENTER_Y, PLJ110_CANVAS_H) :
	    fPLJ110Fill ? plj110_fill_normalized(y, fPanelH) :
	    (IOFixed)(((int64_t)(y + fOffY) * 65536) / fLogicalH);
	/* PLJ110: panel border outside the presented display maps to its edge. */
	if (nx < 0) nx = 0; else if (nx > 0xffff) nx = 0xffff;
	if (ny < 0) ny = 0; else if (ny > 0xffff) ny = 0xffff;
	bool moved = down && (nx != fX[finger] || ny != fY[finger]);
	if (was == down && !moved) {
		IOLockUnlock(fLock);
		return;
	}
	if (!was && down) {
		// The centered canvas has its own edges. Include the borders that
		// clamp onto them, and latch the classification until finger-up.
		const int left = point ? PLJ110_FILL_CENTER_X : 0;
		const int top = point ? PLJ110_FILL_CENTER_Y : 0;
		const int right = point ? left + PLJ110_CANVAS_W : fPanelW;
		const int bottom = point ? top + PLJ110_CANVAS_H : fPanelH;
		fEdge[finger] = x < left + PLJ110_TOUCH_EDGE_PX || x >= right - PLJ110_TOUCH_EDGE_PX ||
		    y < top + PLJ110_TOUCH_EDGE_PX || y >= bottom - PLJ110_TOUCH_EDGE_PX;
	}

	collection = IOHIDEvent::digitizerEvent(now, 0, kIOHIDDigitizerTransducerTypeHand, false, 0, 0, 0);
	if (!collection) {
		IOLockUnlock(fLock);
		return;
	}
	collection->setIntegerValue(kIOHIDEventFieldDigitizerCollection, TRUE);

	UInt32 cmask = 0;
	for (int i = 0; i < PLJ110_TOUCH_FINGERS; i++) {
		bool d = (i == finger) ? down : fDown[i];
		if (i != finger && !d) {
			continue;
		}
		IOFixed fx = (i == finger && down) ? nx : fX[i];
		IOFixed fy = (i == finger && down) ? ny : fY[i];
		IOHIDEvent *child = IOHIDEvent::digitizerEvent(now, (UInt32)i + 2, kIOHIDDigitizerTransducerTypeFinger,
		    d, d ? 1 : 0, fx, fy);
		if (!child) {
			continue;
		}
		UInt32 mask = fEdge[i] ? kIOHIDDigitizerEventFromEdgeTip : 0;
		if (i == finger) {
			if (was != down) {
				mask |= kIOHIDDigitizerEventTouch | kIOHIDDigitizerEventRange;
			}
			if (moved) {
				mask |= kIOHIDDigitizerEventPosition;
			}
			if (!was && down) {
				mask |= kIOHIDDigitizerEventIdentity;
			}
		}
		child->setIntegerValue(kIOHIDEventFieldDigitizerIndex, i);
		child->setIntegerValue(kIOHIDEventFieldDigitizerIdentity, i + 2);
		child->setIntegerValue(kIOHIDEventFieldDigitizerTouch, d);
		child->setIntegerValue(kIOHIDEventFieldDigitizerEventMask, mask);
		collection->appendChild(child);
		child->release();
		cmask |= mask;
		any |= d;
	}
	fDown[finger] = down;
	if (down) {
		fX[finger] = nx;
		fY[finger] = ny;
	}
	collection->setFixedValue(kIOHIDEventFieldDigitizerX, nx);
	collection->setFixedValue(kIOHIDEventFieldDigitizerY, ny);
	collection->setIntegerValue(kIOHIDEventFieldDigitizerRange, any);
	collection->setIntegerValue(kIOHIDEventFieldDigitizerTouch, any);
	collection->setIntegerValue(kIOHIDEventFieldDigitizerEventMask, cmask);
	collection->setIntegerValue(kIOHIDEventFieldDigitizerButtonMask, any ? 1 : 0);
	IOLockUnlock(fLock);

	if (was != down) {
		IOLog("PLJ110 HID: touch %d %s at %d,%d%s\n", finger, down ? "down" : "up", x, y,
		    fEdge[finger] ? " edge" : "");
	}
	dispatchEvent(collection);
	collection->release();
}

/* key: 0 power (side button), 1 volume up, 2 volume down, 3 home,
 * 4 Action Button (OPPO Snap Key GPIO14). Action usage not publicly
 * documented; default Consumer Mute 0xe2 (ringer-switch legacy usage),
 * overridable via plj110_action_usage=<decimal> for device A/B. */
extern "C" void
plj110_hid_key(int key, int down)
{
	static const UInt32 usages[] = {
		kHIDUsage_Csmr_Power, kHIDUsage_Csmr_VolumeIncrement,
		kHIDUsage_Csmr_VolumeDecrement, kHIDUsage_Csmr_Menu,
	};

	if (!gPLJ110Buttons)
		return;
	if (key == 4) {
		static int actionUsage = -1;
		if (actionUsage < 0) {
			actionUsage = plj110_arg("plj110_action_usage", 0xe2);
			IOLog("PLJ110 HID: action button usage=0x%x page=consumer\n",
			    actionUsage);
		}
		gPLJ110Buttons->key((UInt32)actionUsage, down != 0);
	} else if (key >= 0 && key < (int)(sizeof(usages) / sizeof(usages[0]))) {
		gPLJ110Buttons->key(usages[key], down != 0);
	}
}

extern "C" void
plj110_hid_touch(int finger, int down, int x, int y)
{
	if (gPLJ110Touch) {
		gPLJ110Touch->touch(finger, down != 0, x, y);
	}
}

#include "PLJ110AmbientLight.inc"
#include "PLJ110Barometer.inc"

#include "PLJ110Proximity.inc"
#include "PLJ110Accelerometer.inc"
#include "PLJ110GyroCompass.inc"
