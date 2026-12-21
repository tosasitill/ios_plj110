/* Real SCP gyro (MTK4 icm456xy) + mag (MTK2 akm09919) HID services.
 * Events: kIOHIDEventTypeGyro (20) 16.16 rad/s, kIOHIDEventTypeCompass
 * (21) 16.16 uT, dispatched only on fresh DATA (copyEvent NULL when
 * stale). Standard Sensor usages; whether iOS 27 motiond/locationd
 * match these (vs an Apple-vendor usage) is a device-qualification
 * question, not claimed here. Heading itself is kern.plj110_heading. */
#include "../PLJ110Motion.h"
#include "../PLJ110ALS.h"
#include <sys/errno.h>
#include "IOHIDEventServiceKeys_Private.h"

static bool plj110_vector_mode3(void)
{
 int sensors=0,mode=0,has_sensors;
 has_sensors=PE_parse_boot_argn("plj110s",&sensors,sizeof(sensors))?1:0;
 mode=(sensors&16)?3:0;
 if (!PE_parse_boot_argn("plj110_motion",&mode,sizeof(mode)) && !has_sensors)
  mode=plj110_arg("plj110_motion",0); /* board default 3; =0 opts out */
 return plj110_early_is() && mode==3;
}

#define PLJ110_VECTOR_HID(NAME,MTK,USAGE,PRODUCT,EVENTFN,EVTYPE) \
class NAME : public IOHIDEventService { \
 OSDeclareDefaultStructors(NAME); \
public: \
 bool start(IOService *) APPLE_KEXT_OVERRIDE; \
 void stop(IOService *) APPLE_KEXT_OVERRIDE; \
 void free(void) APPLE_KEXT_OVERRIDE; \
 UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Sensor; } \
 UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return USAGE; } \
 UInt32 getProductID() APPLE_KEXT_OVERRIDE { return PRODUCT; } \
 UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return 20000; } \
 IOHIDEvent *copyEvent(IOHIDEventType,IOHIDEvent *,IOOptionBits) APPLE_KEXT_OVERRIDE; \
 IOHIDEvent *copyMatchingEvent(OSDictionary *) APPLE_KEXT_OVERRIDE; \
 IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE; \
private: \
 static void poll(OSObject *,IOTimerEventSource *); \
 IOHIDEvent *makeEvent(const plj110_vector_sample &,IOOptionBits); \
 void cleanup(); \
 IOTimerEventSource *fTimer; uint64_t fSequence; bool fValid; \
}; \
OSDefineMetaClassAndStructors(NAME,IOHIDEventService); \
bool NAME::start(IOService *p) { \
 if (!plj110_vector_mode3()) return false; \
 fTimer=NULL;fSequence=0;fValid=false; \
 if (!IOHIDEventService::start(p) || plj110_motion_init()) return false; \
 fTimer=IOTimerEventSource::timerEventSource(this,&NAME::poll); \
 if (!fTimer || _hidWorkLoop->addEventSource(fTimer)!=kIOReturnSuccess) { \
  OSSafeReleaseNULL(fTimer);cleanup();return false; } \
 setProperty("PLJ110VectorBackend","shared-scp"); \
 setProperty("PLJ110VectorMTKType",(UInt32)MTK,32); \
 setProperty("PLJ110VectorDataValid",kOSBooleanFalse); \
 int e=plj110_als_start_shared_transport(); \
 registerService();fTimer->setTimeoutUS(20000); \
 IOLog("PLJ110 VECTOR: HID registered type=%u usage=0x20/0x%x errno=%d; DATA required\n", \
     MTK,USAGE,e); \
 return true; } \
void NAME::cleanup() { \
 if (fTimer) { fTimer->cancelTimeout();fTimer->disable(); \
  if (_hidWorkLoop) _hidWorkLoop->removeEventSource(fTimer); \
  OSSafeReleaseNULL(fTimer); } \
 /* Admission shutdown is owned by PLJ110Accelerometer::cleanup. */ } \
void NAME::stop(IOService *p) { cleanup();IOHIDEventService::stop(p); } \
void NAME::free() { cleanup();IOHIDEventService::free(); } \
IOHIDEvent *NAME::makeEvent(const plj110_vector_sample &s,IOOptionBits o) { \
 IOHIDEvent *e=IOHIDEvent::EVENTFN(s.host_time,s.fixed[0],s.fixed[1],s.fixed[2], \
     kIOHIDMotionTypeNormal,0,(UInt32)s.sequence,o); \
 if (e) e->setSenderID(getRegistryEntryID()); return e; } \
IOHIDEvent *NAME::copyEvent(IOHIDEventType t,IOHIDEvent *,IOOptionBits o) { \
 if (t!=EVTYPE) return NULL; plj110_vector_sample s; \
 if (plj110_vector_copy_sample(MTK,&s)) return NULL; return makeEvent(s,o); } \
IOHIDEvent *NAME::copyMatchingEvent(OSDictionary *m) { \
 if (!m) return NULL; \
 OSNumber *t=OSDynamicCast(OSNumber,m->getObject(kIOHIDMatchingEventTypeKey)); \
 return t?copyEvent((IOHIDEventType)t->unsigned64BitValue(),NULL,0):NULL; } \
void NAME::poll(OSObject *o,IOTimerEventSource *timer) { \
 NAME *self=(NAME *)o; \
 plj110_vector_sample s;bool fresh=plj110_vector_copy_sample(MTK,&s)==0; \
 if (fresh!=self->fValid) { self->fValid=fresh; \
  self->setProperty("PLJ110VectorDataValid",fresh?kOSBooleanTrue:kOSBooleanFalse); \
  IOLog("PLJ110 VECTOR type=%u %s\n",MTK,fresh?"valid":"stale/unavailable"); } \
 if (fresh && s.sequence!=self->fSequence) { \
  IOHIDEvent *e=self->makeEvent(s,0); \
  if (e) { self->fSequence=s.sequence;self->dispatchEvent(e);e->release(); } } \
 timer->setTimeoutUS(20000); } \
IOReturn NAME::setProperties(OSObject *p) { \
 /* ReportInterval accepted as metadata; physical cadence is the shared \
  * 50 Hz motion stream (accel configure owns the interval). */ \
 return OSDynamicCast(OSDictionary,p)?kIOReturnSuccess:kIOReturnBadArgument; }

PLJ110_VECTOR_HID(PLJ110Gyro,PLJ110_GYRO_MTK_TYPE,
    kHIDUsage_Snsr_Motion_Gyrometer3D,0x6994,gyroEvent,kIOHIDEventTypeGyro)
PLJ110_VECTOR_HID(PLJ110Compass,PLJ110_MAG_MTK_TYPE,
    kHIDUsage_Snsr_Orientation_Compass3D,0x6995,compassEvent,kIOHIDEventTypeCompass)
