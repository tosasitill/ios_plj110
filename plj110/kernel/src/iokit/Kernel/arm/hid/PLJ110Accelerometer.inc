/* 20H392 BKOrientationManager 100079fe4 matches built-in ff00/3.
 * BKAccelerometerInterface 100043cc8..100043cf8 reads type13 XYZ (16.16 g).
 * CMDeviceOrientationManager's separate Apple motion port is adapted by the
 * own-code iOS bridge; this esuc service also feeds ordinary accel clients. */
#include "../PLJ110Motion.h"
#include "../PLJ110ALS.h"
#include <sys/errno.h>
#include "IOHIDEventServiceKeys_Private.h"
class PLJ110Accelerometer : public IOHIDEventService {
 OSDeclareDefaultStructors(PLJ110Accelerometer);
public:
 bool start(IOService *) APPLE_KEXT_OVERRIDE;
 void stop(IOService *) APPLE_KEXT_OVERRIDE;
 void free(void) APPLE_KEXT_OVERRIDE;
 UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return 0xff00; }
 UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return 3; }
 UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0x6991; }
 UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return fIntervalUs; }
 IOHIDEvent *copyEvent(IOHIDEventType,IOHIDEvent *,IOOptionBits) APPLE_KEXT_OVERRIDE;
 IOHIDEvent *copyMatchingEvent(OSDictionary *) APPLE_KEXT_OVERRIDE;
 IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE;
private:
 static void poll(OSObject *,IOTimerEventSource *);
 static IOReturn configure(OSObject *,void *,void *,void *,void *);
 IOHIDEvent *makeEvent(const plj110_motion_sample &,IOOptionBits);
 void cleanup();
 IOTimerEventSource *fTimer;
 UInt32 fIntervalUs;
 uint64_t fSequence;
 bool fActive,fValid;
 int fError;
};
OSDefineMetaClassAndStructors(PLJ110Accelerometer,IOHIDEventService);
bool PLJ110Accelerometer::start(IOService *p)
{
 int sensors=0,mode=0,has_sensors;
 has_sensors=PE_parse_boot_argn("plj110s",&sensors,sizeof(sensors))?1:0;
 mode=(sensors&16)?3:0;
 if (!PE_parse_boot_argn("plj110_motion",&mode,sizeof(mode)) && !has_sensors)
  mode=plj110_arg("plj110_motion",0); /* board default 3; =0 opts out */
 if (!plj110_early_is() || mode!=3) return false;
 fTimer=NULL;fIntervalUs=20000;fSequence=0;fActive=fValid=false;fError=0;
 if (!IOHIDEventService::start(p) || plj110_motion_init()) return false;
 fActive=true;
 fTimer=IOTimerEventSource::timerEventSource(this,&PLJ110Accelerometer::poll);
 if (!fTimer || _hidWorkLoop->addEventSource(fTimer)!=kIOReturnSuccess) {
  OSSafeReleaseNULL(fTimer);cleanup();return false;
 }
 setName("accel");setProperty("name","accel");setProperty("Product","PLJ110 Accelerometer");
 setProperty("PLJ110MotionBackend","shared-scp");setProperty("PLJ110MotionDataValid",kOSBooleanFalse);
 int e=plj110_als_start_shared_transport();
 if (e) plj110_motion_native_disconnect(e);
 registerService();fTimer->setTimeoutUS(20000);
 IOLog("PLJ110 MOTION: HID registered accel built-in ff00/3 native SCP errno=%d; no synthetic orientation\n",e);
 return true;
}
void PLJ110Accelerometer::cleanup()
{
 if (fTimer) {
  fTimer->cancelTimeout();fTimer->disable();
  if (_hidWorkLoop) _hidWorkLoop->removeEventSource(fTimer);
  OSSafeReleaseNULL(fTimer);
 }
 if (fActive) { plj110_motion_shutdown();fActive=false; }
}
void PLJ110Accelerometer::stop(IOService *p) { cleanup();IOHIDEventService::stop(p); }
void PLJ110Accelerometer::free() { cleanup();IOHIDEventService::free(); }
IOHIDEvent *PLJ110Accelerometer::makeEvent(const plj110_motion_sample &s,IOOptionBits options)
{
 IOHIDEvent *e=IOHIDEvent::accelerometerEvent(s.host_time,s.fixed_g[0],s.fixed_g[1],s.fixed_g[2],
     kIOHIDMotionTypeNormal,0,(UInt32)s.sequence,options);
 if (e) e->setSenderID(getRegistryEntryID());
 return e;
}
IOHIDEvent *PLJ110Accelerometer::copyEvent(IOHIDEventType t,IOHIDEvent *m __unused,IOOptionBits o)
{
 if (t!=kIOHIDEventTypeAccelerometer) return NULL;
 plj110_motion_sample s;if (plj110_motion_copy_sample(&s)) return NULL;
 return makeEvent(s,o);
}
IOHIDEvent *PLJ110Accelerometer::copyMatchingEvent(OSDictionary *m)
{
 if (!m) return NULL;
 OSNumber *t=OSDynamicCast(OSNumber,m->getObject(kIOHIDMatchingEventTypeKey));
 return t && t->unsigned64BitValue()==kIOHIDEventTypeAccelerometer?copyEvent(kIOHIDEventTypeAccelerometer,NULL,0):NULL;
}
void PLJ110Accelerometer::poll(OSObject *o,IOTimerEventSource *timer)
{
 PLJ110Accelerometer *self=(PLJ110Accelerometer *)o;
 plj110_motion_status st;plj110_motion_copy_status(&st);
 if (st.error!=self->fError) {
  self->fError=st.error;self->setProperty("PLJ110MotionErrno",(UInt32)st.error,32);
  IOLog("PLJ110 MOTION: SCP errno=%d\n",st.error);
 }
 self->setProperty("PLJ110MotionSCPEnabled",st.enabled?kOSBooleanTrue:kOSBooleanFalse);
 plj110_motion_sample s;bool fresh=plj110_motion_copy_sample(&s)==0;
 if (fresh!=self->fValid) {
  self->fValid=fresh;self->setProperty("PLJ110MotionDataValid",fresh?kOSBooleanTrue:kOSBooleanFalse);
  IOLog("PLJ110 MOTION: accelerometer %s\n",fresh?"valid":"stale/unavailable");
 }
 if (fresh && self->fIntervalUs && s.sequence!=self->fSequence) {
  IOHIDEvent *e=self->makeEvent(s,0);
  if (e) {
   self->fSequence=s.sequence;self->dispatchEvent(e);e->release();
   if (s.sequence==1) IOLog("PLJ110 MOTION: DATA raw=%d/%d/%d fixed-g=%d/%d/%d seq=%llu\n",
       s.raw[0],s.raw[1],s.raw[2],s.fixed_g[0],s.fixed_g[1],s.fixed_g[2],s.sequence);
  }
 }
 timer->setTimeoutUS(self->fIntervalUs?self->fIntervalUs:20000);
}
IOReturn PLJ110Accelerometer::configure(OSObject *o,void *arg,void *,void *,void *)
{
 PLJ110Accelerometer *self=(PLJ110Accelerometer *)o;OSDictionary *p=(OSDictionary *)arg;
 OSObject *v=p->getObject(kIOHIDReportIntervalKey);
 if (v) {
  OSNumber *n=OSDynamicCast(OSNumber,v);
  if (!n) return kIOReturnBadArgument;
  uint64_t us=n->unsigned64BitValue();
  if (us && (us<10000 || us>1000000)) return kIOReturnBadArgument;
  /* ReportInterval=0 is an original backboardd startup write. It suppresses
   * push events, NOT copyEvent or the iOS orientation bridge's physical stream.
   * Keep physical 50 Hz for that bridge; slower HID clients only decimate. */
  int e=plj110_motion_set_interval(us && us<20000?(UInt32)us:20000);
  if (e) return kIOReturnNotReady;
  self->fIntervalUs=(UInt32)us;self->setProperty(kIOHIDReportIntervalKey,(UInt32)us,32);
  if (self->fTimer) self->fTimer->setTimeoutUS(us?(UInt32)us:20000);
  IOLog("PLJ110 MOTION: iOS ReportInterval=%llu us (native cadence <=20ms)\n",us);
 }
 /* Shake thresholds are retained as client metadata only. Never synthesize
  * shake events without implementing/qualifying Apple's detection contract. */
 if (p->getObject("Shake")) self->setProperty("Shake",p->getObject("Shake"));
 return kIOReturnSuccess;
}
IOReturn PLJ110Accelerometer::setProperties(OSObject *p)
{
 OSDictionary *d=OSDynamicCast(OSDictionary,p);
 return !d?kIOReturnBadArgument:_hidGate?_hidGate->runAction(&PLJ110Accelerometer::configure,d):kIOReturnNotReady;
}
