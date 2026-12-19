/* 20H392 backboardd: BKHIDUISensorConfiguratorFactory::_proximityServiceWrapper
 * 0x100046f0c matches DeviceUsagePage=0xff00, DeviceUsage=8. Its block at
 * 0x100047134 requires Placement=1. Discrete wrapper writes DetectionMode
 * (0..5) at 0x10002bfd4. Proximity processor reads field0xe0000 and bit6
 * at 0x10002cd48/0x10002cdd8: Receiver MASK, not ambient-light/biometric.
 * Keep native esuc ABI and original userspace untouched. */
#include "../PLJ110Proximity.h"
#include "../PLJ110ALS.h"
#include <sys/errno.h>
#include "IOHIDEventServiceKeys_Private.h"
#include <libkern/c++/OSCollectionIterator.h>
class PLJ110Proximity : public IOHIDEventService {
 OSDeclareDefaultStructors(PLJ110Proximity);
public:
 bool start(IOService *) APPLE_KEXT_OVERRIDE;
 void stop(IOService *) APPLE_KEXT_OVERRIDE;
 void free(void) APPLE_KEXT_OVERRIDE;
 UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return 0xff00; }
 UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return 8; }
 UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0x6998; }
 UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return fIntervalUs; }
 IOHIDEvent *copyEvent(IOHIDEventType,IOHIDEvent *,IOOptionBits) APPLE_KEXT_OVERRIDE;
 IOHIDEvent *copyMatchingEvent(OSDictionary *) APPLE_KEXT_OVERRIDE;
 IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE;
 bool open(IOService *,IOOptionBits,void *,Action) APPLE_KEXT_OVERRIDE;
private:
 static void poll(OSObject *,IOTimerEventSource *);
 static IOReturn rearmOpen(OSObject *,void *,void *,void *,void *);
 static IOReturn configure(OSObject *,void *,void *,void *,void *);
 void removeTimer();
 IOHIDEvent *makeEvent(const plj110_prox_sample &,IOOptionBits);
 IOTimerEventSource *fTimer;
 uint64_t fSequence;
 UInt32 fIntervalUs,fDetectionMode;
 bool fIngressActive,fValid,fReplay;
 int fError;
 uint32_t fOpenCount,fSetPropCount,fEdgeCount;
 int fLastNear; /* -1 unknown, else last dispatched near/far */
};
OSDefineMetaClassAndStructors(PLJ110Proximity,IOHIDEventService);
bool PLJ110Proximity::start(IOService *provider)
{
 int sensors=0,mode=0,has_sensors;
 has_sensors=PE_parse_boot_argn("plj110s",&sensors,sizeof(sensors))?1:0;
 mode=(sensors&8)?3:0;
 if (!PE_parse_boot_argn("plj110_prox",&mode,sizeof(mode)) && !has_sensors) mode=plj110_arg("plj110_prox",0);
 if (!plj110_early_is() || mode<1 || mode>3) return false;
 fTimer=NULL; fSequence=0; fIntervalUs=200000; fDetectionMode=0;
 fIngressActive=fValid=fReplay=false; fError=0;
 fOpenCount=fSetPropCount=fEdgeCount=0; fLastNear=-1;
 if (!IOHIDEventService::start(provider)) return false;
 if (plj110_prox_init(mode)) return false;
 fIngressActive=true;
 fTimer=IOTimerEventSource::timerEventSource(this,&PLJ110Proximity::poll);
 if (!fTimer || _hidWorkLoop->addEventSource(fTimer)!=kIOReturnSuccess) {
  OSSafeReleaseNULL(fTimer); plj110_prox_shutdown(); fIngressActive=false; return false;
 }
 setProperty("Product","PLJ110 Front Proximity");
 setProperty("Placement",(UInt32)1,32);
 setProperty("DetectionMode",(UInt32)0,32);
 setProperty("PLJ110ProxBackend",mode==2?"diagnostic":mode==3?"shared-scp-waiting":"mtk-ingress");
 setProperty("PLJ110ProxDataValid",kOSBooleanFalse);
 setProperty("PLJ110ProxPhysicalTransportReady",kOSBooleanFalse);
 setProperty("PLJ110ProxDiagnostic",mode==2?kOSBooleanTrue:kOSBooleanFalse);
 setProperty("PLJ110ProxOpenCount",(UInt32)0,32);
 setProperty("PLJ110ProxSetPropCount",(UInt32)0,32);
 setProperty("PLJ110ProxEdgeCount",(UInt32)0,32);
 /* Publish identity so iOS can request DetectionMode. This is NOT a claim
  * of available samples: copyEvent remains NULL until real DATA arrives. */
 if (mode==3) {
  int error=plj110_als_start_shared_transport();
  if (error) { plj110_prox_native_disconnect(error); fError=error; }
  setProperty("PLJ110ProxErrno",(UInt32)error,32);
 }
 registerService(); fTimer->setTimeoutUS(fIntervalUs);
 IOLog("PLJ110 PROX: HID registered usage=ff00/8 Placement=1 mode=%d; OFF awaiting DetectionMode/shared SCP (no fabricated far event)\n",mode);
 return true;
}
void PLJ110Proximity::removeTimer()
{
 if (fTimer) {
  fTimer->cancelTimeout(); fTimer->disable();
  if (_hidWorkLoop) _hidWorkLoop->removeEventSource(fTimer);
  OSSafeReleaseNULL(fTimer);
 }
 if (fIngressActive) { plj110_prox_shutdown(); fIngressActive=false; }
}
void PLJ110Proximity::stop(IOService *p) { removeTimer(); IOHIDEventService::stop(p); }
void PLJ110Proximity::free(void) { removeTimer(); IOHIDEventService::free(); }
IOHIDEvent *PLJ110Proximity::makeEvent(const plj110_prox_sample &s,IOOptionBits options)
{
 IOHIDEvent *event=IOHIDEvent::proximityEvent(s.host_time,
     s.near?kIOHIDProximityDetectionReceiver:0,(UInt32)0,options);
 if (event) event->setSenderID(getRegistryEntryID());
 return event;
}
IOHIDEvent *PLJ110Proximity::copyEvent(IOHIDEventType type,IOHIDEvent *matching __unused,IOOptionBits options)
{
 if (type!=kIOHIDEventTypeProximity) return NULL;
 plj110_prox_sample sample; if (plj110_prox_copy_sample(&sample)) return NULL;
 return makeEvent(sample,options);
}
IOHIDEvent *PLJ110Proximity::copyMatchingEvent(OSDictionary *matching)
{
 if (!matching) return NULL;
 OSNumber *type=OSDynamicCast(OSNumber,matching->getObject(kIOHIDMatchingEventTypeKey));
 if (!type || type->unsigned64BitValue()!=kIOHIDEventTypeProximity) return NULL;
 return copyEvent(kIOHIDEventTypeProximity,NULL,0);
}
void PLJ110Proximity::poll(OSObject *owner,IOTimerEventSource *sender)
{
 PLJ110Proximity *self=(PLJ110Proximity *)owner;
 plj110_prox_status status; plj110_prox_copy_status(&status);
 self->setProperty("PLJ110ProxSCPEnabled",status.enabled?kOSBooleanTrue:kOSBooleanFalse);
 self->setProperty("PLJ110ProxControlPending",status.pending?kOSBooleanTrue:kOSBooleanFalse);
 self->setProperty("PLJ110ProxSCPReady",status.ready?kOSBooleanTrue:kOSBooleanFalse);
 if (status.error!=self->fError) {
  self->fError=status.error; self->setProperty("PLJ110ProxErrno",(UInt32)status.error,32);
  IOLog("PLJ110 PROX: transport errno=%d; no synthetic screen state\n",status.error);
 }
 plj110_prox_sample sample;
 bool fresh=plj110_prox_copy_sample(&sample)==0;
 if (fresh!=self->fValid) {
  self->fValid=fresh; self->setProperty("PLJ110ProxDataValid",fresh?kOSBooleanTrue:kOSBooleanFalse);
  if (!fresh) self->removeProperty("PLJ110ProxNear");
 }
 self->setProperty("PLJ110ProxPhysicalTransportReady",fresh && status.mode==3?kOSBooleanTrue:kOSBooleanFalse);
 if (!fresh) self->fReplay=false;
 if (fresh && (sample.sequence!=self->fSequence || self->fReplay)) {
  IOHIDEvent *event=self->makeEvent(sample,0);
  if (event) {
   self->fReplay=false;
   self->fSequence=sample.sequence;
   self->setProperty("PLJ110ProxNear",sample.near?kOSBooleanTrue:kOSBooleanFalse);
   self->setProperty("PLJ110ProxOneshot",(UInt32)sample.oneshot,32);
   self->setProperty("PLJ110ProxSteps",(UInt32)sample.steps,32);
   self->setProperty("PLJ110ProxSequence",sample.sequence,64);
   /* near/far edge probe: acceptance needs an edge, not just samples.
    * Count/log transitions of the dispatched level (replay of the same
    * level is not an edge). */
   if (self->fLastNear != (int)sample.near) {
    self->fEdgeCount++;
    self->setProperty("PLJ110ProxEdgeCount",self->fEdgeCount,32);
    IOLog("PLJ110 PROX: edge %s -> %s seq=%llu count=%u\n",
        self->fLastNear<0?"unknown":self->fLastNear?"near":"far",
        sample.near?"near":"far",sample.sequence,self->fEdgeCount);
    self->fLastNear=(int)sample.near;
   }
   self->dispatchEvent(event); event->release();
   IOLog("PLJ110 PROX: dispatch seq=%llu near=%u mask=%x oneshot=%d steps=%d source=%s\n",
       sample.sequence,sample.near,sample.near?0x40:0,sample.oneshot,sample.steps,
       sample.diagnostic?"DIAGNOSTIC":status.mode==3?"SCP":"external-ingress");
  }
 }
 sender->setTimeoutUS(self->fIntervalUs);
}
IOReturn PLJ110Proximity::configure(OSObject *owner,void *arg0,void *,void *,void *)
{
 PLJ110Proximity *self=(PLJ110Proximity *)owner; OSDictionary *p=(OSDictionary *)arg0;
 /* Probe: iOS 27 backboardd may write keys beyond DetectionMode/
  * ReportInterval; unknown keys used to succeed silently, hiding a
  * renamed enable contract. Log every key name+type (capped). */
 self->fSetPropCount++;
 self->setProperty("PLJ110ProxSetPropCount",self->fSetPropCount,32);
 if (self->fSetPropCount<=24) {
  OSCollectionIterator *it=OSCollectionIterator::withCollection(p);
  OSSymbol *k;
  while (it && (k=OSDynamicCast(OSSymbol,it->getNextObject()))!=NULL) {
   OSObject *v=p->getObject(k);
   OSNumber *num=OSDynamicCast(OSNumber,v);
   IOLog("PLJ110 PROX: setProperties %s = %s %llu\n",k->getCStringNoCopy(),
       v?v->getMetaClass()->getClassName():"null",
       num?num->unsigned64BitValue():0);
  }
  OSSafeReleaseNULL(it);
 }
 OSObject *d=p->getObject("DetectionMode"),*i=p->getObject(kIOHIDReportIntervalKey);
 UInt32 mode=self->fDetectionMode,us=self->fIntervalUs;
 if (d) {
  OSNumber *n=OSDynamicCast(OSNumber,d);
  if (!n || n->unsigned64BitValue()>5) return kIOReturnBadArgument;
  mode=n->unsigned32BitValue();
 }
 if (i) {
  OSNumber *n=OSDynamicCast(OSNumber,i);
  if (!n || n->unsigned64BitValue()<20000 || n->unsigned64BitValue()>1000000) return kIOReturnBadArgument;
  us=n->unsigned32BitValue();
 }
 if (d || i) {
  int error=plj110_prox_set_enabled(mode!=0,us);
  if (error && error!=EAGAIN) return error==EBUSY?kIOReturnBusy:kIOReturnNotReady;
  /* 20H392 backboardd clears its filtered/object state on passive/monitoring
   * -> active. All nonzero modes share our physical on-change stream, so
   * stable near need not produce a new DATA sequence. Re-arm one still-valid
   * snapshot on the next poll, retaining its original timestamp/provenance.
   * This is HID state replay, not another measurement or an ENABLE ACK.
   * Keep the request latched across same-mode/cadence writes and allocation
   * failure; OFF or unavailable backend DATA cancels it. */
  if (!mode) self->fReplay=false;
  else if (self->fDetectionMode && mode!=self->fDetectionMode) self->fReplay=true;
  self->fDetectionMode=mode; self->fIntervalUs=us;
  self->setProperty("DetectionMode",mode,32);
  self->setProperty(kIOHIDReportIntervalKey,us,32);
  IOLog("PLJ110 PROX: iOS DetectionMode=%u interval=%u requested -> %d%s\n",mode,us,error,
      error==EAGAIN?" (deferred until shared SCP READY/LIST)":"");
 }
 /* Original iOS also writes these; retain metadata, don't reset calibration
  * or claim unknown factory configuration has reached the chip. */
 const char *keys[]={"ReceiverProximityReset","ScreenUnlocked"};
 for (unsigned k=0;k<2;k++) if (p->getObject(keys[k])) {
  self->setProperty(keys[k],p->getObject(keys[k]));
  IOLog("PLJ110 PROX: iOS property %s (metadata only; no AP register writes)\n",keys[k]);
 }
 return kIOReturnSuccess;
}
IOReturn PLJ110Proximity::setProperties(OSObject *properties)
{
 OSDictionary *p=OSDynamicCast(OSDictionary,properties);
 if (!p) return kIOReturnBadArgument;
 return _hidGate?_hidGate->runAction(&PLJ110Proximity::configure,p):kIOReturnNotReady;
}
IOReturn PLJ110Proximity::rearmOpen(OSObject *owner,void *,void *,void *,void *)
{
 PLJ110Proximity *self=(PLJ110Proximity *)owner;
 self->fOpenCount++;
 self->setProperty("PLJ110ProxOpenCount",self->fOpenCount,32);
 if (self->fDetectionMode) self->fReplay=true;
 return kIOReturnSuccess;
}
bool PLJ110Proximity::open(IOService *client,IOOptionBits options,void *context,Action action)
{
 bool opened=IOHIDEventService::open(client,options,context,action);
 /* Close removes the subscriber, not the enabled on-change stream. A late
  * subscriber/reopen must see a still-valid level even if no new edge occurs.
  * Base open has released IOService arbitration before we acquire the gate.
  * Only latch here: the userclient sets state Open after this method returns,
  * so a synchronous callback would be discarded. The next gated poll uses
  * the real snapshot without changing its timestamp or DATA sequence. */
 if (opened && _hidGate) (void)_hidGate->runAction(&PLJ110Proximity::rearmOpen);
 return opened;
}
