// SPDX-License-Identifier: MIT
// Native Metal API frontend over the bridge (bridge/NativeMetalObjects.h): the pinned metal2vulkan runtime over the native PLJ110 PanVK loader.
// MT6993 hardware access belongs to the PLJ110 KMD, not this API layer. Same shape as the offline frontend: the device is a dynamically allocated subclass of the target's own _MTLDevice that
// only adds this file's implementations; every other object is an own class answering the Metal protocol methods it implements.
// Every result comes from the runtime and the GPU: a refused call returns nil/NO with the runtime's reason, an encoder call the runtime
// refuses fails its command buffer (status Error, handlers run) instead of being dropped. A selector this frontend does not implement is
// reported through the missing-selector hook before the usual exception, so a hardware run names the gap.
// Shared events stay within this process. Resource, heap, argument-buffer and indirect APIs
// use the same runtime. Drawable presentation follows successful command completion.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <string>
#include <functional>
#include <pthread.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <CommonCrypto/CommonDigest.h>
#include <cstring>
#include <cstdlib>
#include "PLJ110BufferManager.h"
#include "bridge/NativeMetalObjects.h"
#include "NativeBridgeMetalFrontend.h"


static NmbDevice *gDevice;
static id gDeviceObject;
static uint64_t gRegistryID;
static std::atomic<unsigned> gShaderCoreCount{0};
extern "C" void native_bridge_metal_set_shader_core_mask(uint64_t mask) {
 gShaderCoreCount.store((unsigned)__builtin_popcountll(mask));
}
static NSString *gName;
static void (*gMissing)(const char *, const char *);

// What this device has been asked and refused, for the plugin's status line (native_bridge_metal_status): commits, render/compute pipelines made,
// refusals, and the last two refusals' texts. Counters only; nothing here changes a result.
static std::atomic<uint64_t> gCommits,gCommitFailures,gPipelines,gProblems,gCompleted;
// What the render server actually asks of the GPU (int-141: 59 commits in 200 s, and a desktop that behaves like CPU compositing): render passes,
// draws, the pixels of their first colour attachment, compute dispatches, blits and the largest pass (pixels).
static std::atomic<uint64_t> gPasses,gDraws,gPassPixels,gDispatches,gBlits,gBiggestPass,gFullScreenPasses;
// Where the time goes on the CPU side of the bridge: pipeline, library and function creation (count, total and slowest, in microseconds), and the
// last commits with what each held and how long the GPU took (commit to completion).
static uint64_t nowUs() {return clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000;}
// Phase 0 encode timing (plj110t only; docs/graphics/native-fastpath-phase0-20261129.md).
// metal2vulkan records Vulkan commands inside each encode call on the caller's thread, so
// commit->submit misses most translation CPU. PLJ110ENC() sums wall time spent inside the
// runtime's encode/draw/set/blit/end calls per process; off it is one static bool test.
static bool plj110TelemetryEnabled();
static std::atomic<uint64_t> gEncNs{0},gEncCalls{0},gEncMaxNs{0},gOpenUs{0},gOpenCbs{0},gOpenMaxUs{0};
static void plj110EncMax(std::atomic<uint64_t> &m,uint64_t v){uint64_t c=m.load(std::memory_order_relaxed);while(v>c&&!m.compare_exchange_weak(c,v,std::memory_order_relaxed)){}}
struct PLJ110EncScope {
 uint64_t t=0;bool on;
 PLJ110EncScope():on(plj110TelemetryEnabled()){if(on)t=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);}
 ~PLJ110EncScope(){if(!on)return;const uint64_t d=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-t;
  gEncNs.fetch_add(d,std::memory_order_relaxed);gEncCalls.fetch_add(1,std::memory_order_relaxed);plj110EncMax(gEncMaxNs,d);}
};
#define PLJ110ENC(e) ([&]{PLJ110EncScope plj110enc_scope_;return (e);}())
// Diagnostic state must not retain resources, copy setBytes, format render
// graphs or add GPU readbacks on the normal path. Opt in at boot, once per
// process; pixel readback is a separate, explicitly intrusive option.
struct PLJ110CaptureOptions {bool inputs=false,pixels=false,geometry=false,frame=false,startGiven=false;uint64_t geometryStartUs=45000000;
 bool tracksGeometry() const {return geometry||frame;}};
static const PLJ110CaptureOptions &captureOptions() {
 static const PLJ110CaptureOptions options=[] {
  PLJ110CaptureOptions out;
  char args[4096]={};size_t bytes=sizeof(args)-1;
  if(sysctlbyname("kern.bootargs",args,&bytes,nullptr,0))return out;
  args[sizeof(args)-1]=0;
  auto enabled=[&](const char *key) {
   const size_t n=strlen(key);
   for(const char *p=args;*p;) {
    while(*p && (unsigned char)*p<=32)++p;
    const char *end=p;while(*end && (unsigned char)*end>32)++end;
    if((size_t)(end-p)==n && !memcmp(p,key,n))return true;
    p=end;
   }
   return false;
  };
  out.pixels=enabled("plj110_metal_pixels=1");
  out.inputs=out.pixels||enabled("plj110_metal_capture=1");
  // The current payload has only five boot-arg bytes spare; plj110vg is the
  // exact short alias, not a substring match or a change to the payload ABI.
  out.geometry=enabled("plj110_metal_geometry=1")||enabled("plj110vg");
  // Exact token, bounded decimal seconds; never enable other diagnostics.
  const char *key="plj110_metal_geometry_start=";const size_t n=strlen(key);
  for(const char *p=args;*p;) {
   while(*p && (unsigned char)*p<=32)++p;
   const char *end=p;while(*end && (unsigned char)*end>32)++end;
   if((size_t)(end-p)>n && !memcmp(p,key,n)) {
    uint64_t seconds=0;bool valid=true;
    for(const char *q=p+n;q<end;++q){if(*q<'0'||*q>'9'||seconds>3600){valid=false;break;}seconds=seconds*10+(*q-'0');}
    if(valid && seconds<=3600){out.geometryStartUs=seconds*1000000;out.startGiven=true;}
   }
   p=end;
  }
  NSLog(@"PLJ110 METAL capture: inputs=%u pixels=%u;opt-in diagnostics",out.inputs,out.pixels);
  if(out.geometry)NSLog(@"PLJ110 GEOM capture: start_us=%llu windows=3x30s max_draws=18 indices=96;CPU-only",(unsigned long long)out.geometryStartUs);
  // plj110vf: whole backboardd command buffers (every draw) at fixed uptimes,
  // plus a GPU copy of each draw's vertex/index bytes compared after completion.
  // plj110vt = plj110vf plus the 32 MiB tiler heap (plj110tb); both do not fit the boot-arg bound.
  out.frame=enabled("plj110vf")||enabled("plj110vt");
  if(out.frame)NSLog(@"PLJ110 FRAME capture: start_us=%llu triggers=3x20s cbs_per_trigger=3 max_draws=400;CPU snapshot+coverage+texture/surface+FBF",
   (unsigned long long)(out.startGiven?out.geometryStartUs:60000000ull));
  return out;
 }();
 return options;
}
// Opt-in reader for the telemetry table. The bundle exports the table but the
// kernel never pulls it, so the rows reach the log only when the boot args
// contain the exact token plj110_telemetry=1. The payload has ~5 bytes spare, so
// plj110t is the exact short alias (like plj110vg), not a substring match. Logging
// happens on a utility queue so the completion callback and the
// commit-to-completion samples it reports are not distorted by NSLog.
static bool plj110TelemetryEnabled() {
 static const bool enabled=[] {
  char args[4096]={};size_t bytes=sizeof(args)-1;
  if(sysctlbyname("kern.bootargs",args,&bytes,nullptr,0))return false;
  args[sizeof(args)-1]=0;
  for(const char *p=args;*p;) {
   while(*p && (unsigned char)*p<=32)++p;
   const char *end=p;while(*end && (unsigned char)*end>32)++end;
   const size_t n=(size_t)(end-p);
   if((n==14 && !memcmp(p,"plj110_telemetry=1",14)) || (n==3 && !memcmp(p,"plj110t",3)))return true;
   p=end;
  }
  return false;
 }();
 return enabled;
}
static const uint64_t kTelemetryCommits=120;
static void emitTelemetry() {
 char *table=(char *)malloc(8192);
 if(!table)return;
 const size_t n=native_bridge_metal_telemetry(table,8192);
 for(size_t at=0;at<n;) {
  char *line=table+at;
  char *nl=(char *)memchr(line,'\n',n-at);
  if(nl)*nl='\0';
  NSLog(@"PLJ110 METAL %s",line);
  if(!nl)break;
  at=(size_t)(nl-table)+1;
 }
 free(table);
}
struct Timed {std::atomic<uint64_t> count{0},total{0},slowest{0};
 std::atomic<uint32_t> buckets[32]{};   // floor(log2(microseconds)), 32 buckets
 // Sample an already-measured duration. Every caller must go through this:
 // a count/total-only increment leaves the histogram empty and makes the
 // percentiles fall back to max.
 void record(uint64_t took){count++;total+=took;uint64_t seen=slowest.load();
  while(took>seen && !slowest.compare_exchange_weak(seen,took)){}
  const uint32_t bucket=took?63u-(uint32_t)__builtin_clzll(took):0u;buckets[bucket>31?31:bucket]++;}
 void add(uint64_t began){record(nowUs()-began);}};
// Upper bound of the bucket that contains the requested rank: p95<=reported.
static uint64_t timedPercentile(const Timed &t,unsigned percent) {
 const uint64_t n=t.count.load();if(!n)return 0;
 const uint64_t rank=((uint64_t)percent*n+99)/100;uint64_t seen=0;
 for(unsigned b=0;b<32;b++){seen+=t.buckets[b].load();if(seen>=rank)return b>=31?t.slowest.load():(1ull<<(b+1))-1;}
 return t.slowest.load();
}
static Timed gTimePipeline,gTimeLibrary,gTimeFunction,gTimeEncodeToCommit;
static Timed gTimeWaitScheduled,gTimeWaitCompleted;
static Timed gTimeResourceWait;
static Timed gTimeSubmit,gTimeQueue;
static std::atomic<uint64_t> gResourceChecks,gResourceSkipped,gInFlightMax;
struct EncodedWork {uint32_t passes,draws,dispatches,blits;uint64_t pixels;};
struct CommitRecord {uint64_t committedUs=0,callbackUs=0,ageUs=0;int64_t scheduledUs=-1;uint32_t index=0;EncodedWork work={};};
static CommitRecord gCommitRing[32];
static std::mutex gCommitLock;
static std::mutex gProblemLock;
static char gLastProblems[2][200];
static void noteProblem(NSString *what) {
 gProblems++;
 std::lock_guard<std::mutex> lock(gProblemLock);
 memcpy(gLastProblems[1],gLastProblems[0],sizeof gLastProblems[0]);
 strlcpy(gLastProblems[0],what.UTF8String?:"?",sizeof gLastProblems[0]);
}
#define NBLOG(...) do{NSString *nbText=[NSString stringWithFormat:__VA_ARGS__];NSLog(@"%@",nbText);noteProblem(nbText);}while(0)
// The pixel formats textures were asked for (first eight distinct), with how many were refused: native_bridge_metal_formats.
static uint32_t gFormats[8];static unsigned gFormatCount;static std::atomic<uint64_t> gTextureRefusals;
static void noteFormat(uint32_t format,bool made) {
 std::lock_guard<std::mutex> lock(gProblemLock);
 if(!made)gTextureRefusals++;
 for(unsigned i=0;i<gFormatCount;i++)if(gFormats[i]==format)return;
 if(gFormatCount<8)gFormats[gFormatCount++]=format;
}
static NSError *nbError(NSString *why) {
 return [NSError errorWithDomain:@"org.blu-sharky.native-metal" code:-1 userInfo:@{NSLocalizedDescriptionKey:why?:@"refused"}];
}
static NSString *lastError() {return [NSString stringWithUTF8String:nmb_last_error()];}

#include "NativeMetalCompiler.inc"

@interface NBObject : NSObject
@property(atomic,copy) NSString *label;
// Plugin 280 (AdrenoMetal 86fd95c): a command buffer names the object from now on (YES) until it completed or went (NO). A buffer,
// texture or heap is not discarded meanwhile (nmb_buffer_hold). Nothing for any other object.
- (void)purgeHold:(BOOL)hold;
@end
// Purgeable discard: the age timer runs while something Volatile or Empty may still go (NativeMetalPurge.rs).
static void plj110ArmPurgeAge();
// The bridge's setPurgeableState: answer (0: refused) as Metal's state, arming the age timer for a Volatile or Empty object.
static MTLPurgeableState plj110PurgeAnswer(uint64_t answer,MTLPurgeableState asked,const char *what);
@implementation NBObject
- (void)purgeHold:(BOOL)hold {(void)hold;}
- (id<MTLDevice>)device {return gDeviceObject;}
- (void)doesNotRecognizeSelector:(SEL)selector {
 if(gMissing)gMissing(class_getName(object_getClass(self)),sel_getName(selector));
 noteProblem([NSString stringWithFormat:@"missing %s %s",class_getName(object_getClass(self)),sel_getName(selector)]);
 [super doesNotRecognizeSelector:selector];
}
@end

// ---- resources ----
// The wait takes a strong snapshot of already-committed buffers; new commits require the
// caller's usual resource synchronization. Storage dependency checks are in the runtime.
static NSMutableSet *gInFlight;
static void waitForResource(id resource);
// Resource SPI the runtime has no state for: no protected content (Metal's default options), and no owner transfer
// (memory attribution is the kernel driver's, by the importing task), refused as not supported.
#define NB_RESOURCE_SPI \
- (uint64_t)protectionOptions {return 0;} \
- (id<MTLHeap>)heap {return _parentHeap;} \
- (int)setOwnerWithIdentity:(unsigned)identity {(void)identity;return 46; /* KERN_NOT_SUPPORTED */} \
- (void)waitUntilComplete {waitForResource(self);}
@interface NBBuffer : NBObject
@property(nonatomic) NmbBuffer *handle;
@property(nonatomic) MTLResourceOptions options;
@property(nonatomic) void *wrapped;
@property(nonatomic,strong) id<MTLHeap> parentHeap;   // the heap that made the buffer, nil otherwise
@property(nonatomic) NSUInteger heapOffset;
@property(nonatomic) uint64_t scopeBase,scopeBytes;   // IOSurface import range registered for the cache scope, else 0
@property(nonatomic) BOOL scopeNoCopy;                 // registered as a no-copy import: unregistered at dealloc
@end
@interface NBTexture : NBObject
@property(nonatomic) uint64_t traceID;
@property(nonatomic) NmbTexture *handle;
@property(nonatomic) NmbTextureDescriptor descriptor;
@property(nonatomic,strong) NBBuffer *buffer;
@property(nonatomic) IOSurfaceRef surface;
@property(nonatomic) NSUInteger offset,rowBytes,surfacePlane;
@property(nonatomic,strong) id<MTLTexture> parent;
@property(nonatomic,strong) id<MTLHeap> parentHeap;
@property(nonatomic) NSUInteger heapOffset;
@end
#include "PLJ110TileProbe.inc"
// Pipeline priming (M3): background, resumable warm-up of the system
// metallib inventory once the desktop is quiet. See PLJ110MetalPriming.inc.
#include "PLJ110MetalPriming.inc"
// Frame metrics (M4 step a): windowed completion rate, stutter gaps and
// commit-ring retention for the telemetry table. See PLJ110MetalFrameMetrics.inc.
#include "PLJ110MetalFrameMetrics.inc"
// Buffer Manager metadata. Registration and reference calls are advisory: a
// metadata miss never refuses a Metal resource, and the kernel backend still
// owns allocation, mapping and cache maintenance.
static uint64_t bufferKey(const void *handle) {return (uint64_t)(uintptr_t)handle;}
static uint32_t bufferUsageFromMetal(MTLTextureUsage usage) {
 uint32_t out=0;
 if(usage&MTLTextureUsageShaderRead)out|=PLJ110BufferUsageSampled;
 if(usage&MTLTextureUsageShaderWrite)out|=PLJ110BufferUsageStorage;
 if(usage&MTLTextureUsageRenderTarget)out|=PLJ110BufferUsageRenderTarget;
 return out;
}
static void registerRootBuffer(NmbBuffer *handle,uint32_t kind,uint32_t ownership,uint64_t bytes,uint64_t surface_id) {
 if(!handle)return;
 struct PLJ110BufferDesc desc;memset(&desc,0,sizeof(desc));
 desc.abi=PLJ110_BUFFER_ABI;desc.kind=kind;desc.ownership=ownership;
 desc.bytes=bytes;desc.surface_id=surface_id;
 desc.plane_count=1;desc.planes[0].size=bytes;
 plj110_buffer_register(bufferKey(handle),&desc);
}
static void registerBufferView(NmbTexture *handle,uint64_t parent,uint32_t kind,uint32_t ownership,
                               uint32_t usage,uint32_t format_domain,uint32_t format,
                               uint64_t width,uint64_t height,uint64_t offset,uint64_t stride,uint64_t bytes,
                               uint64_t surface_id) {
 if(!handle)return;
 struct PLJ110BufferDesc desc;memset(&desc,0,sizeof(desc));
 desc.abi=PLJ110_BUFFER_ABI;desc.kind=kind?kind:PLJ110BufferKindGPUOwned;desc.ownership=ownership;
 desc.usage=usage;desc.format_domain=format_domain;desc.format=format;
 desc.width=width;desc.height=height;desc.bytes=bytes;desc.parent=parent;desc.surface_id=surface_id;
 desc.plane_count=1;desc.planes[0].offset=offset;desc.planes[0].stride=stride;desc.planes[0].size=bytes;
 plj110_buffer_register(bufferKey(handle),&desc);
}
static uint32_t bufferKind(NmbBuffer *handle) {
 struct PLJ110BufferDesc desc;struct PLJ110BufferLifecycle life;
 return handle&&plj110_buffer_describe(bufferKey(handle),&desc,&life)?desc.kind:PLJ110BufferKindUnknown;
}
static uint64_t bufferSurfaceID(NmbBuffer *handle) {
 struct PLJ110BufferDesc desc;struct PLJ110BufferLifecycle life;
 return handle&&plj110_buffer_describe(bufferKey(handle),&desc,&life)?desc.surface_id:0;
}
static void plj110_release_no_copy_block(void *context,void *pointer,uint64_t length) {
 void (^block)(void *,NSUInteger)=(__bridge_transfer void (^)(void *,NSUInteger))context;
 if(block)block(pointer,(NSUInteger)length);
}
/* Frontend cache scope (rev252bx). The kernel's post phase may skip per-job CPU
   maintenance of a registered IOSurface import only while no pending command
   buffer acquired it (and only with boot-arg plj110_cache_scope=1). The publish
   phase never skips on scope since the 2026-11-28 round3 kernel fix, so
   acquiring is a post-phase/telemetry signal, not a correctness prerequisite
   for CPU->GPU visibility. Values match PLJ110RenderScopeOperation. */
extern "C" bool nmb_cache_scope(uint32_t operation,uint64_t address,uint64_t bytes);
enum {NBScopeRegister=1,NBScopeUnregister=2,NBScopeAcquire=3,NBScopeRelease=4,NBScopeHoldAll=5,NBScopeReleaseAll=6};
static std::atomic<bool> gScopeOff{false};
static bool scopeCall(uint32_t op,uint64_t address,uint64_t bytes) {
 if(gScopeOff.load(std::memory_order_relaxed))return false;
 const bool ok=nmb_cache_scope(op,address,bytes);
 // Only an unavailable scope client turns the feature off; a full kernel table
 // just leaves that import unregistered (full maintenance).
 // Probe with an Unregister of a range that is never registered (not page aligned).
 if(!ok&&op==NBScopeRegister&&!nmb_cache_scope(NBScopeUnregister,1,1))gScopeOff.store(true);
 return ok;
}
static void plj110_release_import_surface(void *context,void *pointer,uint64_t length) {
 scopeCall(NBScopeUnregister,(uint64_t)(uintptr_t)pointer,length);   // before the range can be reused
 CFRelease((IOSurfaceRef)context);
}
@implementation NBBuffer
- (void)dealloc {
 // rev252cb: a no-copy import leaves the cache scope when its Metal object goes (a command buffer that used it held it
 // until completion). Unregistered imports are never skipped, so an import that outlives this keeps full maintenance.
 if(_scopeNoCopy&&_scopeBytes)nmb_cache_scope(NBScopeUnregister,_scopeBase,_scopeBytes);
 if(_handle)plj110_buffer_unregister(bufferKey(_handle));nmb_buffer_release(_handle);
 // A heap whose last resource went may be discarded now.
 if(_parentHeap)plj110ArmPurgeAge();
}
- (void)purgeHold:(BOOL)hold {if(hold)nmb_buffer_hold(_handle);else nmb_buffer_unhold(_handle);}
- (NSUInteger)length {return nmb_buffer_length(_handle);}
- (void *)contents {return nmb_buffer_contents(_handle);}
- (uint64_t)gpuAddress {return nmb_buffer_gpu_address(_handle);}
- (MTLResourceOptions)resourceOptions {return _options;}
- (MTLStorageMode)storageMode {return (MTLStorageMode)((_options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift);}
- (MTLCPUCacheMode)cpuCacheMode {return (MTLCPUCacheMode)((_options&MTLResourceCPUCacheModeMask)>>MTLResourceCPUCacheModeShift);}
- (MTLHazardTrackingMode)hazardTrackingMode {return (MTLHazardTrackingMode)((_options&MTLResourceHazardTrackingModeMask)>>MTLResourceHazardTrackingModeShift);}
- (void)didModifyRange:(NSRange)range {
 if(range.location>self.length||range.length>self.length-range.location)NBLOG(@"native-metal: didModifyRange outside buffer");
 // Shared storage is cleaned under exclusive ownership by native submission.
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
 return plj110PurgeAnswer(nmb_buffer_set_purgeable_state(_handle,state),state,"buffer");
}
- (NSUInteger)allocatedSize {return nmb_buffer_allocated_size(_handle);}
- (IOSurfaceRef)iosurface {return nullptr;}   // a buffer is never the backing of a surface here (surfaces back textures)
NB_RESOURCE_SPI
@end
// Reuse only an import still held by a texture/view or pending command. Weak
// values never extend a GPU allocation's lifetime. The strong buffer snapshot
// and its retained surface prevent object/address reuse during a hit. A new
// mapping, allocation identity or size needs a separate import; ordinary
// caller-owned no-copy buffers do not enter this cache.
static NSMapTable<NSValue *,NBBuffer *> *gSurfaceImports;
static std::mutex gSurfaceImportLock;
static NBBuffer *surfaceBuffer(IOSurfaceRef surface,void *base,size_t bytes) {
 struct Key {uint64_t identity,address,bytes;};
 const Key value={IOSurfaceGetID(surface),(uintptr_t)base,bytes};
 NSValue *key=value.identity?[NSValue valueWithBytes:&value objCType:@encode(Key)]:nil;
 std::lock_guard<std::mutex> lock(gSurfaceImportLock);
 if(!gSurfaceImports)gSurfaceImports=[NSMapTable strongToWeakObjectsMapTable];
 NBBuffer *buffer=key?[gSurfaceImports objectForKey:key]:nil;
 if(buffer)return buffer;
 NmbBuffer *handle=nmb_buffer_new_no_copy_releasing(gDevice,base,bytes,MTLResourceStorageModeShared,plj110_release_import_surface,(void *)CFRetain(surface));
 if(!handle){CFRelease(surface);NBLOG(@"native-metal: surface import refused: %@",lastError());return nil;}
 buffer=[NBBuffer new];buffer.handle=handle;buffer.options=MTLResourceStorageModeShared;
 // The surface stays owned by its creator; the import (and this metadata) is
 // the runtime's reference. Size is the pinned page-rounded allocation.
 registerRootBuffer(handle,PLJ110BufferKindIOSurface,PLJ110BufferOwnershipImported,bytes,IOSurfaceGetID(surface));
 if(scopeCall(NBScopeRegister,(uint64_t)(uintptr_t)base,bytes)){buffer.scopeBase=(uint64_t)(uintptr_t)base;buffer.scopeBytes=bytes;}
 if(key) {
  // Bound metadata without retaining old frames. Evicting an association is
  // harmless: its owners still retain the actual import until their own end.
  if(gSurfaceImports.count>=256) {
   for(NSValue *old in gSurfaceImports.keyEnumerator.allObjects)
    if(![gSurfaceImports objectForKey:old])[gSurfaceImports removeObjectForKey:old];
   if(gSurfaceImports.count>=256)[gSurfaceImports removeObjectForKey:gSurfaceImports.keyEnumerator.nextObject];
  }
  [gSurfaceImports setObject:buffer forKey:key];
 }
 return buffer;
}
static bool textureDescriptor(MTLTextureDescriptor *d,NmbTextureDescriptor *out) {
 if(!d)return false;
 *out={(uint64_t)d.textureType,(uint64_t)d.pixelFormat,d.width,d.height,d.depth,d.mipmapLevelCount,d.sampleCount,d.arrayLength,(uint64_t)d.usage,(uint64_t)d.resourceOptions,(uint64_t)d.allowGPUOptimizedContents,
  {(uint64_t)d.swizzle.red,(uint64_t)d.swizzle.green,(uint64_t)d.swizzle.blue,(uint64_t)d.swizzle.alpha}};
 return true;
}
@implementation NBTexture
- (instancetype)init {if((self=[super init])){static std::atomic<uint64_t> next{0};_traceID=++next;}return self;}
- (void)dealloc {
 if(_handle)plj110_buffer_unregister(bufferKey(_handle));nmb_texture_release(_handle);if(_surface)CFRelease(_surface);
 // What it was made of (a viewed texture, a buffer, a heap) may be discarded now.
 if(_parent||_parentHeap||_buffer)plj110ArmPurgeAge();
}
- (void)purgeHold:(BOOL)hold {if(hold)nmb_texture_hold(_handle);else nmb_texture_unhold(_handle);}
- (MTLTextureType)textureType {return (MTLTextureType)_descriptor.type;}
- (MTLPixelFormat)pixelFormat {return (MTLPixelFormat)_descriptor.format;}
- (NSUInteger)width {return _descriptor.width;}
- (NSUInteger)height {return _descriptor.height;}
- (NSUInteger)depth {return _descriptor.depth;}
- (NSUInteger)mipmapLevelCount {return _descriptor.levels;}
- (NSUInteger)sampleCount {return _descriptor.samples;}
- (NSUInteger)arrayLength {return _descriptor.array_length;}
- (MTLTextureUsage)usage {return (MTLTextureUsage)_descriptor.usage;}
- (MTLResourceOptions)resourceOptions {return (MTLResourceOptions)_descriptor.options;}
- (MTLStorageMode)storageMode {return (MTLStorageMode)((_descriptor.options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift);}
- (MTLCPUCacheMode)cpuCacheMode {return (MTLCPUCacheMode)((_descriptor.options&MTLResourceCPUCacheModeMask)>>MTLResourceCPUCacheModeShift);}
- (BOOL)isFramebufferOnly {return NO;}
- (IOSurfaceRef)iosurface {return _surface;}
- (NSUInteger)iosurfacePlane {return _surfacePlane;}
- (id<MTLBuffer>)buffer {return _surface?nil:(id<MTLBuffer>)_buffer;}
- (NSUInteger)bufferOffset {return _offset;}
- (NSUInteger)bufferBytesPerRow {return _rowBytes;}
- (id<MTLTexture>)parentTexture {return _parent;}
- (NSUInteger)rotation {return 0;}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
 return plj110PurgeAnswer(nmb_texture_set_purgeable_state(_handle,state),state,"texture");
}
NB_RESOURCE_SPI
- (id<MTLTexture>)view:(NmbTexture *)handle {
 if(!handle){NBLOG(@"native-metal: texture view refused: %@",lastError());return nil;}
 NBTexture *view=[NBTexture new];view.handle=handle;NmbTextureDescriptor descriptor;nmb_texture_describe(handle,&descriptor);view.descriptor=descriptor;
 view.parent=(id<MTLTexture>)self;view.buffer=_buffer;view.offset=_offset;view.rowBytes=_rowBytes;view.surfacePlane=_surfacePlane;
 if(_surface)view.surface=(IOSurfaceRef)CFRetain(_surface);
 struct PLJ110BufferDesc inherited;struct PLJ110BufferLifecycle life;
 if(plj110_buffer_describe(bufferKey(_handle),&inherited,&life)) {
  inherited.abi=PLJ110_BUFFER_ABI;inherited.parent=bufferKey(handle);
  plj110_buffer_register(bufferKey(handle),&inherited);
 }
 return (id<MTLTexture>)view;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format {
 return [self view:nmb_texture_new_view(_handle,format,0,nullptr,nullptr,true)];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices {
 const uint64_t l[2]={levels.location,levels.length},s[2]={slices.location,slices.length};
 return [self view:nmb_texture_new_view(_handle,format,type,l,s,false)];
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {
 const uint64_t region[6]={r.origin.x,r.origin.y,r.origin.z,r.size.width,r.size.height,r.size.depth};
 const uint64_t length=(r.size.depth>1?image*(r.size.depth-1):0)+row*r.size.height;
 const bool replaced=nmb_texture_replace(_handle,region,level,slice,bytes,row,image,length);
 if(!replaced)NBLOG(@"native-metal: replaceRegion refused: %@",lastError());
 {NmbTextureDescriptor td=_descriptor;plj110tp_upload("replaceRegion",&td,_handle,r.origin.x,r.origin.y,r.size.width,r.size.height,row,0,replaced);}
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row {
 [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:row bytesPerImage:row*r.size.height];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
 const uint64_t region[6]={r.origin.x,r.origin.y,r.origin.z,r.size.width,r.size.height,r.size.depth};
 const uint64_t length=(r.size.depth>1?image*(r.size.depth-1):0)+row*r.size.height;
 if(!nmb_texture_get_bytes(_handle,bytes,row,image,length,region,level,slice))NBLOG(@"native-metal: getBytes refused: %@",lastError());
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level {
 [self getBytes:bytes bytesPerRow:row bytesPerImage:row*r.size.height fromRegion:r mipmapLevel:level slice:0];
}
@end
// The native kernel owns cache maintenance and DMA handoff for surface imports.
static NBTexture *textureOnBuffer(NBBuffer *buffer,MTLTextureDescriptor *d,NSUInteger offset,NSUInteger row,bool surface) {
 NmbTextureDescriptor descriptor;if(!buffer || !textureDescriptor(d,&descriptor))return nil;
 NmbTexture *handle=nmb_texture_new_on_buffer(buffer.handle,&descriptor,offset,row,surface);
 plj110tp_texture(surface?"on-iosurface":"on-buffer",&descriptor,handle,offset,row);
 if(!handle){NBLOG(@"native-metal: texture over buffer refused: %@",lastError());return nil;}
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);texture.descriptor=descriptor;
 texture.buffer=buffer;texture.offset=offset;texture.rowBytes=row;
 const uint64_t bytes=descriptor.height&&row<=UINT64_MAX/descriptor.height?row*(uint64_t)descriptor.height:0;
 registerBufferView(handle,bufferKey(buffer.handle),
  surface?PLJ110BufferKindIOSurface:bufferKind(buffer.handle),
  surface?PLJ110BufferOwnershipImported:PLJ110BufferOwnershipDriver,
  bufferUsageFromMetal(d.usage),PLJ110BufferFormatMetal,(uint32_t)descriptor.format,
  descriptor.width,descriptor.height,offset,row,bytes,bufferSurfaceID(buffer.handle));
 return texture;
}
@implementation NBBuffer (Textures)
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row {
 return (id<MTLTexture>)textureOnBuffer(self,d,offset,row,false);
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {
 NmbTextureDescriptor descriptor;if(!textureDescriptor(d,&descriptor))return nil;
 NmbTexture *handle=nmb_texture_new_linear(self.handle,&descriptor,offset,row,image);
 plj110tp_texture("linear",&descriptor,handle,offset,row);
 if(!handle){NBLOG(@"native-metal: linear texture refused: %@",lastError());return nil;}
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);texture.descriptor=descriptor;
 texture.buffer=self;texture.offset=offset;texture.rowBytes=row;return (id<MTLTexture>)texture;
}
@end

// ---- libraries, functions, states ----
@interface NBLibrary : NBObject
@property(nonatomic) NmbLibrary *handle;
@property(nonatomic,strong) id storage;
@property(nonatomic) const uint8_t *bytes;
@property(nonatomic) size_t length;
@property(nonatomic) uint64_t diagnosticID;
@property(nonatomic,copy) NSString *origin;
@end
@interface NBFunction : NBObject
@property(nonatomic) NmbFunction *handle;
@property(nonatomic,copy) NSString *name;
@property(nonatomic) MTLFunctionType functionType;
@property(nonatomic,strong) NBLibrary *library;
@property(nonatomic,strong) NSData *bitCodeHashData;
@end
@implementation NBFunction
// _MTLFunction's bitCodeHash (32 bytes), read by the stitched-library path (createStitchingScriptHash): a digest naming this function
// object, its name and a serial no other function in the process has.
- (const void *)bitCodeHash {
 @synchronized(self) {
  if(!_bitCodeHashData) {
   static std::atomic<uint64_t> serial;
   NSData *text=[[NSString stringWithFormat:@"%@#%llu",_name,(unsigned long long)++serial] dataUsingEncoding:NSUTF8StringEncoding];
   NSMutableData *digest=[NSMutableData dataWithLength:CC_SHA256_DIGEST_LENGTH];
   CC_SHA256(text.bytes,(CC_LONG)text.length,(unsigned char *)digest.mutableBytes);
   _bitCodeHashData=digest;
  }
  return _bitCodeHashData.bytes;
 }
}
- (void)dealloc {nmb_function_release(_handle);}
- (MTLFunctionOptions)options {return MTLFunctionOptionNone;}
@end
// The target's own accessors of MTLFunctionConstantValues (as the offline frontend reads them); their ABI is checked before any call.
@interface MTLFunctionConstantValues (NBOriginalConstantAccess)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end
@protocol NBOriginalConstantValue
- (NSUInteger)dataType;
- (void *)data;
- (NSUInteger)index;
- (NSString *)name;
@end
static bool methodABI(id object,SEL selector,const char *encoding) {
 Method method=class_getInstanceMethod(object_getClass(object),selector);
 return method && !strcmp(method_getTypeEncoding(method),encoding);
}
// Packed constant bytes. The AIR binder requires width * lanes, including
// three-wide vectors without their native SIMD storage padding.
static uint64_t constantBytes(uint64_t type) {
 switch(type) {
  case 3:case 29:case 33:return 4;
  case 4:case 30:case 34:return 8;
  case 5:case 31:case 35:return 12;
  case 6:case 32:case 36:return 16;
  case 16:case 37:case 41:return 2;
  case 17:case 38:case 42:return 4;
  case 18:case 39:case 43:return 6;
  case 19:case 40:case 44:return 8;
  case 45:case 49:case 53:return 1;
  case 46:case 50:case 54:return 2;
  case 47:case 51:case 55:return 3;
  case 48:case 52:case 56:return 4;
  case 81:case 85:return 8;
  case 82:case 86:return 16;
  case 83:case 87:return 24;
  case 84:case 88:return 32;
  default:return 0;
 }
}
static NBFunction *ciKernelFunction(NBLibrary *library,NSString *name);
static NSData *functionBitcode(NBFunction *function);
static bool forEachLibraryEntry(NBLibrary *library,const std::function<bool(const std::string &,int)> &visit);
static void logFunctionLookupFailure(NBLibrary *library,NSString *name,NSString *reason);
static void plj110LogFunctionConstants(id function,NSString *name,const std::vector<NmbConstant> &constants);
@implementation NBLibrary
- (instancetype)init {
 if((self=[super init])){static std::atomic<uint64_t> serial{0};_diagnosticID=++serial;}
 return self;
}
- (void)dealloc {nmb_library_release(_handle);}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
 if(NBFunction *kernel=ciKernelFunction(self,name)) {
  // TYPE5 entries are input bitcode, not standalone specialized functions.
  if(values && (!methodABI(values,@selector(newIndexedConstantArray),"@16@0:8") ||
     !methodABI(values,@selector(newNamedConstantArray),"@16@0:8") ||
     [values newIndexedConstantArray].count || [values newNamedConstantArray].count)) {
   if(error)*error=nbError(@"CI kernel constants must be represented in the stitching graph");return nil;
  }
  if(error)*error=nil;return (id<MTLFunction>)kernel;
 }
 if(name && !values) {
  id<MTLFunction> function=[self newFunctionWithName:name];
  if(error)*error=function?nil:nbError([NSString stringWithFormat:@"function %@: %@",name,lastError()]);
  return function;
 }
 if(!name || !values || !methodABI(values,@selector(newIndexedConstantArray),"@16@0:8") || !methodABI(values,@selector(newNamedConstantArray),"@16@0:8")) {
  if(error)*error=nbError(@"unqualified function constant values");return nil;
 }
 MTLFunctionConstantValues *snapshot=[values copy];
 NSArray *indexed=[snapshot newIndexedConstantArray],*named=[snapshot newNamedConstantArray];
 std::vector<NmbConstant> constants;
 for(unsigned group=0;group<2;group++)for(id value in (group?named:indexed)) {
  if(!methodABI(value,@selector(dataType),"Q16@0:8") || !methodABI(value,@selector(data),"^v16@0:8") ||
     !methodABI(value,group?@selector(name):@selector(index),group?"@16@0:8":"Q16@0:8")) {
   if(error)*error=nbError(@"unqualified constant value ABI");return nil;
  }
  id<NBOriginalConstantValue> v=value;
  const uint64_t bytes=constantBytes(v.dataType);
  if(!bytes || !v.data){NBLOG(@"native-metal: function %@ constant type %lu unavailable",name,(unsigned long)v.dataType);if(error)*error=nbError([NSString stringWithFormat:@"constant type %lu is not qualified",(unsigned long)v.dataType]);return nil;}
  constants.push_back({v.dataType,group?0:v.index,group?v.name.UTF8String:nullptr,v.data,bytes});
 }
 const uint64_t functionBegan=nowUs();
 NmbFunction *handle=nmb_function_new_specialized(_handle,name.UTF8String,constants.data(),(uint32_t)constants.size());gTimeFunction.add(functionBegan);
 if(!handle){NSString *reason=lastError();logFunctionLookupFailure(self,name,reason);NBLOG(@"native-metal: specialized function %@ refused: %@",name,reason);if(error)*error=nbError([NSString stringWithFormat:@"specialized function: %@",reason]);return nil;}
 NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);function.library=self;
 plj110LogFunctionConstants(function,name,constants);
 if(error)*error=nil;return (id<MTLFunction>)function;
}
// Original iOS16 _MTLLibrary extracts [pipelineLibrary functionCache] and
// forwards the unchanged name/constants to its cache-aware overload. This
// backend owns its runtime's function/shader cache; Apple cache objects remain
// opaque hints, while every supplied constant still reaches specialization.
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values pipelineLibrary:(id)pipelineLibrary error:(NSError **)error {
 static std::atomic<unsigned> logged{0};
 if(logged.fetch_add(1)<12)NBLOG(@"native-metal: library function %@ constants=%u pipelineLibrary=%s",name,values!=nil,pipelineLibrary?class_getName([pipelineLibrary class]):"nil");
 return [self newFunctionWithName:name constantValues:values error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values functionCache:(id)functionCache error:(NSError **)error {
 (void)functionCache;
 return [self newFunctionWithName:name constantValues:values error:error];
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values completionHandler:(void (^)(id<MTLFunction>,NSError *))handler {
 NSError *error=nil;id<MTLFunction> function=[self newFunctionWithName:name constantValues:values error:&error];
 handler(function,error);
}
- (MTLLibraryType)type {return MTLLibraryTypeExecutable;}
// The descriptor's name and constants; its specialized name only labels Metal's function and its options ask for compile-time work the
// runtime does when the function is made.
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d error:(NSError **)error {
 if(!d.name){if(error)*error=nbError(@"a function name is required");return nil;}
 if(d.constantValues)return [self newFunctionWithName:d.name constantValues:d.constantValues error:error];
 id<MTLFunction> function=[self newFunctionWithName:d.name];
 if(!function){if(error)*error=nbError([NSString stringWithFormat:@"function %@: %@",d.name,lastError()]);return nil;}
 if(error)*error=nil;return function;
}
- (NSArray<NSString *> *)functionNames {
 NSMutableArray *names=[NSMutableArray array];
 for(uint32_t i=0,n=nmb_library_function_count(_handle);i<n;i++) {
  char name[256];nmb_library_function_name(_handle,i,name,sizeof name);[names addObject:[NSString stringWithUTF8String:name]];
 }
 return names;
}
// _MTLLibrary's externFunctionNames: the entries of external linkage (TYPE 5), an empty array for a library without any. iPadOS 27's Core
// Image collects the precompiled kernels' names so (DAGPrecompiledKernels: [CIKernelLibrary externFunctionNames] of ci_stdlib and
// ci_filters) and links a kernel into its DAG only when its name is there or in a stitchable library; without the answer (nil, an unknown
// selector) create_metal_dag gave a null program and iconservicesagent crashed in create_program_and_arguments. Apple's Metal on macOS
// 26.5.1 answers 228 names for its ci_stdlib and 612 for ci_filters, none for a stitchable library.
- (NSArray<NSString *> *)externFunctionNames {
 NSMutableArray<NSString *> *names=[NSMutableArray array];
 forEachLibraryEntry(self,[&](const std::string &entry,int type) {
  if(type==5 && !entry.empty())if(NSString *name=@(entry.c_str()))[names addObject:name];
  return true;
 });
 return names;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
 if(NBFunction *kernel=ciKernelFunction(self,name))return (id<MTLFunction>)kernel;
 const uint64_t functionBegan=nowUs();
 NmbFunction *handle=name?nmb_function_new(_handle,name.UTF8String):nullptr;gTimeFunction.add(functionBegan);if(!handle){if(name)logFunctionLookupFailure(self,name,lastError());return nil;}
 NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);function.library=self;
 return (id<MTLFunction>)function;
}
@end
#include "NativeMetalStitching.inc"

@interface NBComputePipeline : NBObject
@property(nonatomic) NmbComputePipeline *handle;
@end
@implementation NBComputePipeline
- (void)dealloc {nmb_compute_pipeline_release(_handle);}
- (NSUInteger)maxTotalThreadsPerThreadgroup {return nmb_compute_pipeline_max_threads(_handle);}
- (NSUInteger)threadExecutionWidth {return nmb_compute_pipeline_execution_width(_handle);}
@end
@interface NBRenderPipeline : NBObject
@property(nonatomic) NmbRenderPipeline *handle;
@property(nonatomic,copy) NSString *traceVertex,*traceFragment;
@property(nonatomic) uint64_t traceVertexID,traceFragmentID;
@property(nonatomic,strong) MTLVertexDescriptor *traceLayout;
@property(nonatomic,strong) MTLVertexDescriptor *padLayout;   // always kept: plj110PadDraw
@property(nonatomic) BOOL padRasterization;
@property(nonatomic,copy) NSString *traceBlend;
@property(nonatomic,strong) NSArray *traceWriteMasks;   // per colour attachment, MTLColorWriteMask
@end
@implementation NBRenderPipeline
- (void)dealloc {nmb_render_pipeline_release(_handle);}
// The threadgroup size a tile dispatch of this pipeline could use: the device's limit (no tile shaders are offered).
- (NSUInteger)maxTotalThreadsPerThreadgroup {
 uint64_t s[3]={};if(!nmb_device_max_threads_per_threadgroup(gDevice,s))return 0;
 return s[0];
}
@end
@interface NBSampler : NBObject
@property(nonatomic) NmbSampler *handle;
@property(nonatomic,copy) NSString *traceState;
@end
@implementation NBSampler
- (void)dealloc {nmb_sampler_release(_handle);}
- (NSUInteger)pixelFormat {return MTLPixelFormatInvalid;}   // SPI: a sampler built from a plain descriptor names no format
@end
static const char graphSamplersKey=0;
static void graphSampler(id encoder,id sampler,NSUInteger index,uint32_t stage,NSString *lod) {
 if(!captureOptions().inputs||stage!=2||index>=16)return;
 NSMutableDictionary *states=objc_getAssociatedObject(encoder,&graphSamplersKey);
 if(!states){states=[NSMutableDictionary dictionary];objc_setAssociatedObject(encoder,&graphSamplersKey,states,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 if([(id)sampler isKindOfClass:[NBSampler class]])states[@(index)]=[NSString stringWithFormat:@"%@ %@",[(NBSampler *)sampler traceState],lod];
 else [states removeObjectForKey:@(index)];
}
@interface NBDepthStencil : NBObject
@property(nonatomic) NmbDepthStencil *handle;
@end
@implementation NBDepthStencil
- (void)dealloc {nmb_depth_stencil_release(_handle);}
@end

// ---- events and fences ----
@interface NBEvent : NBObject
@property(nonatomic) NmbEvent *handle;
@end
@implementation NBEvent
- (void)dealloc {nmb_event_release(_handle);}
@end
@interface NBSharedEvent : NBEvent
@end
static void notified(void *context,uint64_t value);
@implementation NBSharedEvent
- (uint64_t)signaledValue {return nmb_shared_event_value(self.handle);}
- (void)setSignaledValue:(uint64_t)value {nmb_shared_event_set_value(self.handle,value);}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {return nmb_shared_event_wait(self.handle,value,milliseconds);}
// The block runs on the listener's dispatch queue (Metal's contract); the bridge's listener thread only forwards it there.
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
 if(!block)return;
 dispatch_queue_t queue=listener.dispatchQueue?:dispatch_get_global_queue(QOS_CLASS_DEFAULT,0);
 NSArray *job=@[self,queue,[block copy]];
 if(!nmb_shared_event_notify(self.handle,value,notified,(__bridge_retained void *)job)) {
  (void)(__bridge_transfer NSArray *)(__bridge void *)job;
  NBLOG(@"native-metal: notifyListener refused: %@",lastError());
 }
}
// A handle for another process needs a kernel-backed event this bridge does not have yet: refused, never a handle that could not work.
- (MTLSharedEventHandle *)newSharedEventHandle {
 if(gMissing)gMissing("NBSharedEvent","newSharedEventHandle (cross-process)");
 return nil;
}
@end
static void notified(void *context,uint64_t value) {
 NSArray *job=(__bridge_transfer NSArray *)context;
 id<MTLSharedEvent> event=job[0];MTLSharedEventNotificationBlock block=job[2];
 dispatch_async(job[1],^{block(event,value);});
}
@interface NBFence : NBObject
@property(nonatomic) NmbFence *handle;
@end
@implementation NBFence
- (void)dealloc {nmb_fence_release(_handle);}
@end

// ---- command buffers and encoders ----
@interface NBQueue : NBObject
@property(nonatomic) NmbQueue *handle;
@property(atomic,strong) dispatch_queue_t completionQueue;   // SPI: where command buffers' handlers run (nil: the runtime's thread)
@end
@interface NBCommandBuffer : NBObject {
@public
 EncodedWork encodedWork;   // the command buffer's single encoder thread, not global counter deltas
 uint64_t createdUs;
}
@property(nonatomic) NmbCommandBuffer *handle;
@property(nonatomic,strong) NBQueue *queue;
@property(atomic,copy) NSString *encodeFailure;
@property(atomic) BOOL committed,failedLocally;
@property(nonatomic) uint64_t committedUs;
@property(nonatomic) uint32_t commitIndex;
@property(nonatomic) uint64_t traceID;
@property(nonatomic) BOOL traceGraphUsed;
@property(nonatomic) BOOL traceGeometryUsed;
@property(nonatomic) unsigned traceFrame,traceFrameTrigger,traceFrameDraws;
@property(nonatomic) uint64_t traceFrameBytes;
@property(nonatomic,strong) NSMutableArray *traceFrameCopies;
@property(nonatomic,strong) NSMutableArray *traceFrameReplays;
@property(nonatomic) BOOL traceFrameReplaying;
@property(nonatomic) unsigned tracePixelWindow,tracePixelCount;
@property(nonatomic) uint64_t tracePixelBytes;
@property(nonatomic,strong) NSMutableArray *scheduledHandlers,*completedHandlers;
@property(nonatomic,strong) NSMutableSet *surfaces;
@property(nonatomic,strong) NSMutableData *scopeRanges;   // {base,bytes} pairs acquired at commit
@property(nonatomic) BOOL scopeHoldAll;
// Runtime handles retain storage and no-copy release contexts. Also keep the
// Objective-C texture/heap ancestry through success, and quarantine it on GPU errors.
@property(nonatomic,strong) NSMutableSet *resourceOwners;
// Adds a resource a command names to resourceOwners and holds it against a purge discard until the command buffer completed or went
// (purgeHold:). Called before the command reaches the runtime. disown releases the holds and empties resourceOwners.
- (void)own:(id)resource;
- (void)disown;
@property(atomic) BOOL bufferRefsHeld;
@property(nonatomic,strong) dispatch_group_t handlers;
@property(nonatomic,strong) dispatch_group_t schedulingHandlers;
@property(nonatomic) BOOL schedulingDelivered;
- (void)refuse:(NSString *)what;
@end
@interface NBEncoder : NBObject
@property(nonatomic,readonly) uint64_t globalTraceObjectID;
@property(nonatomic) NmbEncoder *handle;
@property(nonatomic,strong) NBCommandBuffer *commandBuffer;
@end
@interface NBEncoder (PLJ110ResidencyAPI)
- (void)residentResource:(id)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages;
- (void)residentHeap:(id)heap stages:(MTLRenderStages)stages;
@end
static void waitForResource(id resource) {
 const uint64_t began=nowUs();
 NSArray *pending;@synchronized(gInFlight){pending=gInFlight.allObjects;}
 for(NBCommandBuffer *commandBuffer in pending) {
  int dependency=-1;
  if([resource isKindOfClass:[NBBuffer class]])dependency=nmb_command_buffer_uses_buffer(commandBuffer.handle,[(NBBuffer *)resource handle]);
  else if([resource isKindOfClass:[NBTexture class]])dependency=nmb_command_buffer_uses_texture(commandBuffer.handle,[(NBTexture *)resource handle]);
  gResourceChecks++;
  // An unknown result retains the old conservative wait. False means no matching storage
  // (or GPU work already completed), not a fabricated completion for a pending dependency.
  if(dependency!=0)[(id<MTLCommandBuffer>)commandBuffer waitUntilCompleted];else gResourceSkipped++;
 }
 gTimeResourceWait.add(began);
}
@implementation NBEncoder {
 @public
 // Vertex-stage bindings as the app set them, for the partial-vertex-group
 // workaround in NBRenderEncoder (plj110PadDraw): buffer+offset or inline bytes.
 NBBuffer *_padBuf[31];NSUInteger _padOff[31];NSData *_padBytes[31];
}
- (instancetype)init {
 if((self=[super init])) {
  // Stable for the entire encoder lifetime (including after endEncoding), not
  // a recyclable object pointer. PID separates concurrent processes' traces.
  static std::atomic<uint32_t> nextTraceID{0};
  uint32_t serial=nextTraceID.fetch_add(1,std::memory_order_relaxed)+1;
  if(!serial)abort(); // do not silently reuse a trace identity on wrap
  _globalTraceObjectID=((uint64_t)(uint32_t)getpid()<<32)|serial;
 }
 return self;
}
- (void)dealloc {if(_handle)PLJ110ENC(nmb_encoder_discard(_handle));}
- (bool)check:(bool)ok what:(const char *)what {
 if(!ok)[_commandBuffer refuse:[NSString stringWithFormat:@"%s: %@",what,lastError()]];
 return ok;
}
- (void)endEncoding {
 NmbEncoder *handle=_handle;_handle=nullptr;
 if(!handle){[_commandBuffer refuse:@"endEncoding twice"];return;}
 [self check:PLJ110ENC(nmb_encoder_end(handle)) what:"endEncoding"];
}
- (void)insertDebugSignpost:(NSString *)s {(void)s;}
- (void)pushDebugGroup:(NSString *)s {(void)s;}
- (void)popDebugGroup {}
// Stage 0 compute, 1 vertex, 2 fragment (the bridge's numbering).
- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
 if(buffer && ![(id)buffer isKindOfClass:[NBBuffer class]]){[_commandBuffer refuse:@"foreign buffer"];return;}
 if(buffer)[_commandBuffer own:buffer];
 if(stage==1&&index<31){_padBuf[index]=(NBBuffer *)buffer;_padOff[index]=offset;_padBytes[index]=nil;}
 [self check:PLJ110ENC(nmb_encoder_set_buffer(_handle,stage,buffer?[(NBBuffer *)buffer handle]:nullptr,offset,(uint32_t)index)) what:"setBuffer"];
}
- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage {
 if(texture && ![(id)texture isKindOfClass:[NBTexture class]]){[_commandBuffer refuse:@"foreign texture"];return;}
 if(texture)[_commandBuffer own:texture];
 if(texture && [(NBTexture *)texture surface])[_commandBuffer.surfaces addObject:texture];
 [self check:PLJ110ENC(nmb_encoder_set_texture(_handle,stage,texture?[(NBTexture *)texture handle]:nullptr,(uint32_t)index)) what:"setTexture"];
}
- (void)sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage {
 graphSampler(self,sampler,index,stage,@"lod=descriptor");
 if(sampler && ![(id)sampler isKindOfClass:[NBSampler class]]){[_commandBuffer refuse:@"foreign sampler"];return;}
 [self check:PLJ110ENC(nmb_encoder_set_sampler(_handle,stage,sampler?[(NBSampler *)sampler handle]:nullptr,(uint32_t)index)) what:"setSamplerState"];
}
- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage {
 if(stage==1&&index<31){_padBuf[index]=nil;_padOff[index]=0;_padBytes[index]=bytes&&length<=4096?[NSData dataWithBytes:bytes length:length]:nil;}
 [self check:PLJ110ENC(nmb_encoder_set_bytes(_handle,stage,bytes,length,(uint32_t)index)) what:"setBytes"];
}
- (void)fence:(id<MTLFence>)fence stages:(uint64_t)stages update:(bool)update {
 if(![(id)fence isKindOfClass:[NBFence class]]){[_commandBuffer refuse:@"foreign fence"];return;}
 NmbFence *handle=[(NBFence *)fence handle];
 [self check:update?PLJ110ENC(nmb_encoder_update_fence(_handle,handle,stages)):PLJ110ENC(nmb_encoder_wait_fence(_handle,handle,stages)) what:update?"updateFence":"waitForFence"];
}
- (void)updateFence:(id<MTLFence>)fence {[self fence:fence stages:0 update:true];}
- (void)waitForFence:(id<MTLFence>)fence {[self fence:fence stages:0 update:false];}
- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
 // ArgumentTable::set_buffer_offset invalidates inline bytes even at offset
 // zero. Do not resurrect the old setVertexBytes data during padding/restore.
 if(stage==1&&index<31){_padOff[index]=offset;_padBytes[index]=nil;}
 [self check:PLJ110ENC(nmb_encoder_set_buffer_offset(_handle,stage,offset,(uint32_t)index)) what:"setBufferOffset"];
}
@end

@interface NBComputeEncoder : NBEncoder
@end
@implementation NBComputeEncoder
- (MTLDispatchType)dispatchType {return MTLDispatchTypeSerial;}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
 if(![(id)state isKindOfClass:[NBComputePipeline class]]){[self.commandBuffer refuse:@"foreign compute pipeline"];return;}
 [self check:PLJ110ENC(nmb_compute_set_pipeline(self.handle,[(NBComputePipeline *)state handle])) what:"setComputePipelineState"];
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:0];}
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:0];}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:0];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:0];}
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:0];}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:0];
}
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:0];}
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i {
 [self check:PLJ110ENC(nmb_compute_set_threadgroup_memory(self.handle,(uint32_t)n,(uint32_t)i)) what:"setThreadgroupMemoryLength"];
}
- (void)dispatch:(MTLSize)size group:(MTLSize)group threads:(bool)threads {
 gDispatches++;self.commandBuffer->encodedWork.dispatches++;
 const uint64_t s[3]={size.width,size.height,size.depth},g[3]={group.width,group.height,group.depth};
 [self check:PLJ110ENC(nmb_compute_dispatch(self.handle,s,g,threads)) what:"dispatch"];
}
- (void)dispatchThreads:(MTLSize)t threadsPerThreadgroup:(MTLSize)g {[self dispatch:t group:g threads:true];}
- (void)dispatchThreadgroups:(MTLSize)t threadsPerThreadgroup:(MTLSize)g {[self dispatch:t group:g threads:false];}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {[self residentResource:r usage:u stages:0];}
- (void)memoryBarrierWithScope:(MTLBarrierScope)s {[self check:PLJ110ENC(nmb_compute_barrier(self.handle,s)) what:"memoryBarrierWithScope"];}
@end

@interface NBRenderEncoder : NBEncoder
@property(nonatomic,strong) NBRenderPipeline *tracePipeline;
@property(nonatomic,strong) NBRenderPipeline *padPipeline;
@property(nonatomic,strong) NSMutableDictionary *traceBuffers;
@property(nonatomic,strong) NSMutableDictionary *traceTextures;
@property(nonatomic,copy) NSString *tracePass;
@property(nonatomic,strong) NSDictionary *tracePixelOutput;
@property(nonatomic,strong) NBTexture *tracePixelSource;
@property(nonatomic) unsigned traceGraphFirst,traceGraphLast;
@property(nonatomic) MTLViewport traceViewport;
@property(nonatomic) MTLScissorRect traceScissor;
@property(nonatomic) BOOL traceViewportSet,traceScissorSet;
@property(nonatomic,strong) NSMutableDictionary *traceSamplers;
@property(nonatomic,strong) NSArray *traceAttachments;
@property(nonatomic,strong) NSArray *traceAttachmentState;   // per colour attachment: level/slice/load/store
- (void)traceGraph:(MTLPrimitiveType)type count:(NSUInteger)count;
- (void)tracePixelSelect:(bool)blur;
- (void)tracePixelCopy:(NBTexture *)texture role:(NSString *)role;
- (void)traceDraw:(MTLPrimitiveType)type start:(NSUInteger)start count:(NSUInteger)count indices:(NBBuffer *)indices offset:(NSUInteger)offset indexType:(MTLIndexType)indexType baseVertex:(NSInteger)baseVertex instances:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance;
- (void)traceFrameDraw:(MTLPrimitiveType)type start:(NSUInteger)start count:(NSUInteger)count indices:(NBBuffer *)indices offset:(NSUInteger)offset indexType:(MTLIndexType)indexType baseVertex:(NSInteger)baseVertex instances:(NSUInteger)instances;
@end
@implementation NBRenderEncoder
#include "PLJ110BlurCapture.inc"
#include "PLJ110RenderGraphCapture.inc"
#include "PLJ110RenderPixelCapture.inc"
#include "PLJ110FrameCapture.inc"
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
 if(![(id)state isKindOfClass:[NBRenderPipeline class]]){[self.commandBuffer refuse:@"foreign render pipeline"];return;}
 if(captureOptions().inputs||captureOptions().tracksGeometry())self.tracePipeline=(NBRenderPipeline *)state;
 self.padPipeline=(NBRenderPipeline *)state;
 [self check:PLJ110ENC(nmb_render_set_pipeline(self.handle,[(NBRenderPipeline *)state handle])) what:"setRenderPipelineState"];
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:1];}
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:2];}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:1];}
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:2];}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:1];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:2];
}
- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:1];}
- (void)setFragmentBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:2];}
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:1];}
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:2];}
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:2];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:1];}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:2];}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {
 if(state && ![(id)state isKindOfClass:[NBDepthStencil class]]){[self.commandBuffer refuse:@"foreign depth/stencil state"];return;}
 [self check:PLJ110ENC(nmb_render_set_depth_stencil(self.handle,state?[(NBDepthStencil *)state handle]:nullptr)) what:"setDepthStencilState"];
}
- (void)setViewport:(MTLViewport)v {
 if(captureOptions().tracksGeometry()){self.traceViewport=v;self.traceViewportSet=YES;}
 const double values[6]={v.originX,v.originY,v.width,v.height,v.znear,v.zfar};
 [self check:PLJ110ENC(nmb_render_set_viewport(self.handle,values)) what:"setViewport"];
}
- (void)setScissorRect:(MTLScissorRect)r {
 if(captureOptions().tracksGeometry()){self.traceScissor=r;self.traceScissorSet=YES;}
 const uint64_t values[4]={r.x,r.y,r.width,r.height};
 [self check:PLJ110ENC(nmb_render_set_scissor(self.handle,values)) what:"setScissorRect"];
}
// The runtime takes cull mode, winding and fill mode together; this encoder keeps Metal's defaults until each is set.
- (void)raster {
 NSNumber *cull=objc_getAssociatedObject(self,"cull"),*winding=objc_getAssociatedObject(self,"winding"),*fill=objc_getAssociatedObject(self,"fill");
 [self check:PLJ110ENC(nmb_render_set_raster(self.handle,cull.unsignedLongLongValue,winding.unsignedLongLongValue,fill.unsignedLongLongValue)) what:"raster state"];
}
- (void)setCullMode:(MTLCullMode)m {objc_setAssociatedObject(self,"cull",@(m),OBJC_ASSOCIATION_RETAIN);[self raster];}
- (void)setFrontFacingWinding:(MTLWinding)w {objc_setAssociatedObject(self,"winding",@(w),OBJC_ASSOCIATION_RETAIN);[self raster];}
- (void)setTriangleFillMode:(MTLTriangleFillMode)f {objc_setAssociatedObject(self,"fill",@(f),OBJC_ASSOCIATION_RETAIN);[self raster];}
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp {
 [self check:PLJ110ENC(nmb_render_set_depth_bias(self.handle,bias,slope,clamp)) what:"setDepthBias"];
}
- (void)setLineWidth:(float)width {[self check:PLJ110ENC(nmb_render_set_line_width(self.handle,width)) what:"setLineWidth"];}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
 [self check:PLJ110ENC(nmb_render_set_visibility_mode(self.handle,mode,offset)) what:"setVisibilityResultMode"];
}
- (void)setFragmentTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si {
 [self texture:t index:ti stage:2];[self sampler:s index:si stage:2];
}
// Tile shaders and imageblock tile memory (Apple GPU families 4 and up) are not offered: supportsTileShaders answers no, and a call that
// reaches one anyway fails its command buffer.
- (NSUInteger)tileWidth {return 0;}
- (NSUInteger)tileHeight {return 0;}
- (void)setTileTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {(void)t;(void)i;[self.commandBuffer refuse:@"tile shaders are not supported"];}
- (void)setTileBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {(void)p;(void)n;(void)i;[self.commandBuffer refuse:@"tile shaders are not supported"];}
- (void)dispatchThreadsPerTile:(MTLSize)size {(void)size;[self.commandBuffer refuse:@"tile shaders are not supported"];}
- (void)dispatchThreadsPerTile:(MTLSize)size inRegion:(MTLRegion)region {(void)size;(void)region;[self.commandBuffer refuse:@"tile shaders are not supported"];}
- (void)setStencilReferenceValue:(uint32_t)v {[self check:PLJ110ENC(nmb_render_set_stencil_reference(self.handle,v,v)) what:"setStencilReferenceValue"];}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
 [self check:PLJ110ENC(nmb_render_set_stencil_reference(self.handle,f,b)) what:"setStencilReferenceValues"];
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
 const float c[4]={r,g,b,a};[self check:PLJ110ENC(nmb_render_set_blend_color(self.handle,c)) what:"setBlendColor"];
}
// Partial final IDVS vertex group workaround (CPU snapshot by default,
// plj110p0 disables, plj110p2 explicitly opts into experimental indices).
// rev240/241 replays: in non-indexed triangle lists whose vertex
// count is not a multiple of 4, the LAST vertex is intermittently placed wrong
// (Control Center card diagonal split); the same draw padded with copies of its
// last vertex to 12/24/48 vertices was exact and deterministic every time.
// Snapshot mode pads through inline bytes or a CB-owned scratch
// buffer, then restores the app's bindings. Preserve the prefix for nonzero vertexStart: rebasing the
// draw to zero would change vertex_id and raw shader buffer addressing.
// It falls back for anything it cannot copy exactly. CPU snapshots do not
// support private/GPU-produced data or preserve updates after encoding.
// The experimental immutable index stream avoids that copy, but changes the
// hardware path to indexed drawing: repeated indices are not proof of real
// tail-lane execution. 220 showed no pixel acceptance or measured speedup;
// keep it opt-in, not a replacement for the non-indexed replay workaround.
// Application
// indexed/indirect draws remain unchanged in both modes. Compiled vertex-stage
// stores/atomics, rasterization-disabled draws and wireframe are never padded.
// 279: PanVK now pads these draws itself (13-panvk-pad-guard.patch: count
// rounded up to 12, every vertex shader runs its body only below the real
// vertex-ID limit), which also covers vertex_id-derived positions and
// buffers written after encoding. The frontend therefore defaults to off;
// it falls back to the CPU snapshot only when the PanVK guard is disabled
// with plj110g0. plj110p1/plj110p2 still force snapshot/indices for comparison.
static unsigned plj110PadMode() {
 static const unsigned mode=[] {
  bool off=false,legacy=false,indices=false,guard_off=false;char args[4096]={};size_t bytes=sizeof(args)-1;
  if(!sysctlbyname("kern.bootargs",args,&bytes,nullptr,0)) {
   args[sizeof(args)-1]=0;
   for(const char *p=args;*p;){while(*p&&(unsigned char)*p<=32)++p;const char *e=p;while(*e&&(unsigned char)*e>32)++e;
    if(e-p==4&&!memcmp(p,"plj110p0",4))off=true;
    if(e-p==4&&!memcmp(p,"plj110p1",4))legacy=true;
    if(e-p==4&&!memcmp(p,"plj110p2",4))indices=true;
    if(e-p==4&&!memcmp(p,"plj110g0",4))guard_off=true;p=e;}
  }
  const unsigned out=off?0:legacy?1:indices?2:guard_off?1:0;
  NSLog(@"PLJ110 PAD: mode=%u (%s);default=off (PanVK pad guard; plj110g0 -> CPU snapshot) plj110p0=off plj110p1=snapshot plj110p2=experimental indices",out,out==2?"experimental indices":out==1?"CPU snapshot":"off");
  return out;
 }();
 return mode;
}
static std::atomic<uint64_t> gPadDone{0},gPadSkipped{0},gPadLarge{0},gPadStarted{0},gPadInstanced{0};
static std::atomic<uint64_t> gPadIndexHits{0},gPadIndexMisses{0};
static NSUInteger gPadIndexCacheBytes; // under @synchronized(cache)
static NSMutableDictionary<NSNumber *,NBBuffer *> *plj110PadIndexCache() {
 static NSMutableDictionary<NSNumber *,NBBuffer *> *cache;
 static dispatch_once_t once;dispatch_once(&once,^{cache=[NSMutableDictionary new];});
 return cache;
}
static NBBuffer *plj110PadIndices(NSUInteger n,NSUInteger padded) {
 auto *cache=plj110PadIndexCache();NSNumber *key=@(n);
 @synchronized(cache){NBBuffer *found=cache[key];if(found){gPadIndexHits++;return found;}}
 // Real allocation tail as well as draw-count padding: PanVK's IB widening
 // must not end exactly at the last fetched group. Tail is never drawn.
 const NSUInteger bytes=(padded+16)*sizeof(uint32_t);
 NSMutableData *data=[NSMutableData dataWithLength:bytes];
 if(!data)return nil;
 auto *indices=(uint32_t *)data.mutableBytes;
 for(NSUInteger k=0;k<padded+16;k++)indices[k]=(uint32_t)std::min(k,n-1);
 NBBuffer *buffer=(NBBuffer *)[gDeviceObject newBufferWithBytes:indices length:bytes options:MTLResourceStorageModeShared];
 if(!buffer)return nil;
 gPadIndexMisses++;
 // No mutations after publication. CB ownership outlives cache eviction, so
 // overlapping command buffers never overwrite an in-flight index stream.
 @synchronized(cache){
  NBBuffer *found=cache[key];if(found)return found;
  if(cache.count<32&&bytes<=1024*1024-gPadIndexCacheBytes){cache[key]=buffer;gPadIndexCacheBytes+=bytes;}
 }
 return buffer;
}
// AdrenoMetal 46fdc91: keep the ARC dispatch source alive, not a block-local
// variable. We keep no strong IOSurface import pool; only idle runtime objects
// and this small immutable index cache are eligible, never pending resources.
// Plugin 280 purge passes. Pressure discards every idle Volatile/Empty resource; the age timer those idle for the runtime's spare
// age (pressure events are rare while GPU memory is wired). A pass that discarded something logs, at most every 10 s for age.
static std::atomic<uint64_t> gPurgeLogUs{0};
static uint64_t plj110Purge(uint32_t cause,uint64_t idleMs) {
 if(!gDevice)return 0;
 const uint64_t discarded=nmb_device_purge(gDevice,cause,idleMs);
 const uint64_t now=nowUs(),last=gPurgeLogUs.load(std::memory_order_relaxed);
 if(discarded&&(cause==0||now-last>10000000)) {
  gPurgeLogUs.store(now,std::memory_order_relaxed);
  uint64_t pg[16]={};(void)nmb_device_purge_counts(gDevice,pg);
  NSLog(@"PLJ110 PURGE: %lluK by %s | out=%lluM pressure=%llu/%lluM age=%llu/%lluM | again req=%llu/%lluM use=%llu/%lluM empty=%llu | "
        "declared=%lluM pinned=%lluM | left used=%lluM tied=%lluM young=%lluM | fail=%llu pending=%llu",
   (unsigned long long)(discarded>>10),cause?"age":"pressure",(unsigned long long)(pg[9]>>20),
   (unsigned long long)pg[0],(unsigned long long)(pg[1]>>20),(unsigned long long)pg[2],(unsigned long long)(pg[3]>>20),
   (unsigned long long)pg[4],(unsigned long long)(pg[5]>>20),(unsigned long long)pg[6],(unsigned long long)(pg[7]>>20),(unsigned long long)pg[8],
   (unsigned long long)(pg[10]>>20),(unsigned long long)(pg[11]>>20),(unsigned long long)(pg[12]>>20),(unsigned long long)(pg[13]>>20),
   (unsigned long long)(pg[14]>>20),(unsigned long long)pg[15],(unsigned long long)nmb_device_purge_pending(gDevice));
 }
 return discarded;
}
static void plj110ArmPurgeAge() {
 static std::atomic<bool> armed;
 if(!gDevice||!nmb_device_purge_pending(gDevice)||armed.exchange(true))return;
 const uint64_t age=nmb_purge_age_ms();
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(age/2)*(int64_t)NSEC_PER_MSEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  armed.store(false);
  plj110Purge(1,age);
  plj110ArmPurgeAge();
 });
}
static MTLPurgeableState plj110PurgeAnswer(uint64_t answer,MTLPurgeableState asked,const char *what) {
 if(!answer){NBLOG(@"native-metal: %s setPurgeableState refused: %@",what,lastError());return (MTLPurgeableState)0;}
 // Discarded and could not be placed again: still Empty; its next use tries again and fails as an allocation fails.
 if(answer&NMB_PURGE_AGAIN_FAILED)NBLOG(@"native-metal: %s could not be placed again after its discard: %@",what,lastError());
 if(asked==MTLPurgeableStateVolatile||asked==MTLPurgeableStateEmpty)plj110ArmPurgeAge();
 return (MTLPurgeableState)(answer&0xff);
}
static void plj110WatchMemoryPressure() {
 static dispatch_once_t once;static dispatch_source_t source;
 dispatch_once(&once,^{
  source=dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE,0,
   DISPATCH_MEMORYPRESSURE_WARN|DISPATCH_MEMORYPRESSURE_CRITICAL,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
  if(!source)return;
  dispatch_source_set_event_handler(source,^{
   auto *cache=plj110PadIndexCache();
   @synchronized(cache){[cache removeAllObjects];gPadIndexCacheBytes=0;}
   // What callers declared Volatile goes first, so the blocks it empties go with the runtime's kept memory.
   const uint64_t purged=plj110Purge(0,0);
   const uint64_t freed=nmb_device_release_kept_memory(gDevice);
   NSLog(@"PLJ110 METAL pressure: events=%lu purged=%lluK released_blocks=%llu",dispatch_source_get_data(source),(unsigned long long)(purged>>10),(unsigned long long)freed);
  });
  dispatch_activate(source);
 });
}
// Byte widths of Metal vertex formats, not their Vulkan converted formats.
// Unknown formats must not let an attribute extend past the copied record.
static NSUInteger plj110PadAttributeBytes(MTLVertexFormat format) {
 const NSUInteger f=(NSUInteger)format;
 if(f>=1&&f<=12)return 2+(f-1)%3;
 if(f>=13&&f<=27)return 2*(2+(f-13)%3);
 if(f>=28&&f<=39)return 4*(1+(f-28)%4);
 if(f>=40&&f<=42)return 4;
 if(f>=45&&f<=48)return 1;
 if(f>=49&&f<=53)return 2;
 if(f==54||f==55)return 4;
 return 0;
}
- (bool)plj110PadDraw:(MTLPrimitiveType)t start:(NSUInteger)s count:(NSUInteger)n instances:(NSUInteger)i baseInstance:(NSUInteger)b {
 // A partial primitive must stay discarded, not become a real triangle when
 // copies of its last vertex are added. Bound arithmetic before multiplying.
 if(t!=MTLPrimitiveTypeTriangle||n<3||n%12==0||!i||!plj110PadMode())return false;
 if(!self.padPipeline.padRasterization||[objc_getAssociatedObject(self,"fill") unsignedIntegerValue]!=MTLTriangleFillModeFill){gPadSkipped++;return false;}
 if(plj110PadMode()==2) {
  // Metal's non-indexed base_vertex is vertexStart. Vulkan indexed baseVertex
  // is signed: leave overflow/unsupported ranges and partial primitives alone.
  if(n%3||n>65536||s>INT32_MAX||n-1>INT32_MAX-s||i>UINT32_MAX||b>UINT32_MAX){gPadSkipped++;return false;}
  const NSUInteger padded=(n+11)/12*12;
  NBBuffer *indices=plj110PadIndices(n,padded);
  if(!indices){gPadSkipped++;return false;}
  [self.commandBuffer own:indices];
  if(![self check:PLJ110ENC(nmb_render_draw_indexed(self.handle,t,(uint32_t)padded,MTLIndexTypeUInt32,indices.handle,0,
     (uint32_t)i,(int32_t)s,(uint32_t)b)) what:"drawPrimitives (index padded)"])return true;
  const uint64_t done=++gPadDone;
  const bool large=n>96&&++gPadLarge==1,started=s&&++gPadStarted==1,instanced=i>1&&++gPadInstanced==1;
  if(done==1||!(done&16383)||large||started||instanced)
   NSLog(@"PLJ110 PAD: indexed=%llu skipped=%llu large=%llu started=%llu instanced=%llu hits=%llu misses=%llu last=%llu->%llu start=%llu instances=%llu",
    (unsigned long long)done,(unsigned long long)gPadSkipped.load(),(unsigned long long)gPadLarge.load(),
    (unsigned long long)gPadStarted.load(),(unsigned long long)gPadInstanced.load(),(unsigned long long)gPadIndexHits.load(),
    (unsigned long long)gPadIndexMisses.load(),(unsigned long long)n,(unsigned long long)padded,(unsigned long long)s,(unsigned long long)i);
  return true;
 }
 constexpr NSUInteger scratchLimit=1024*1024; // total per draw, not per slot
 if(n%3||n>65536||s>65536){gPadSkipped++;return false;}
 MTLVertexDescriptor *layout=self.padPipeline.padLayout;
 if(!layout){gPadSkipped++;return false;}
 const NSUInteger padN=(n+11)/12*12;
 const NSUInteger records=s+padN;
 uint32_t slots=0;
 NSUInteger attributeEnd[31]={};
 for(unsigned a=0;a<31;a++) {
  MTLVertexAttributeDescriptor *ad=layout.attributes[a];
  if(ad.format==MTLVertexFormatInvalid)continue;
  if(ad.bufferIndex>=31){gPadSkipped++;return false;}
  MTLVertexBufferLayoutDescriptor *vl=layout.layouts[ad.bufferIndex];
  // These bindings do not advance with the padded vertex count. Leave the
  // original per-instance/constant buffers intact, including baseInstance.
  if(vl.stepFunction==MTLVertexStepFunctionConstant||vl.stepFunction==MTLVertexStepFunctionPerInstance)continue;
  const NSUInteger width=plj110PadAttributeBytes(ad.format);
  if(vl.stepFunction!=MTLVertexStepFunctionPerVertex||vl.stepRate!=1||
     !width||ad.offset>vl.stride||width>vl.stride-ad.offset){gPadSkipped++;return false;}
  attributeEnd[ad.bufferIndex]=std::max(attributeEnd[ad.bufferIndex],ad.offset+width);
  slots|=1u<<ad.bufferIndex;
 }
 if(!slots){gPadSkipped++;return false;}
 NSData *data[31]={};
 NBBuffer *scratch[31]={};
 NSUInteger totalBytes=0;
 for(unsigned k=0;k<31;k++)if(slots>>k&1) {
  MTLVertexBufferLayoutDescriptor *vl=layout.layouts[k];
  const uint64_t stride=vl.stride;
  // The old arbitrary 96 vertex / 4096 byte limits excluded text batches.
  // Larger snapshots use a real buffer, not an oversized setVertexBytes.
  if(!stride||stride>scratchLimit||records>(scratchLimit-totalBytes)/stride){gPadSkipped++;return false;}
  totalBytes+=records*stride;
  const uint8_t *src=nullptr;uint64_t avail=0;
  if(_padBuf[k]) {
   NBBuffer *buffer=_padBuf[k];
   if(buffer.storageMode!=MTLStorageModeShared||!buffer.contents||_padOff[k]>buffer.length){gPadSkipped++;return false;}
   src=(const uint8_t *)buffer.contents+_padOff[k];avail=buffer.length-_padOff[k];
  } else if(_padBytes[k]){src=(const uint8_t *)_padBytes[k].bytes;avail=_padBytes[k].length;}
  const NSUInteger used=s+n;
  const NSUInteger last=(used-1)*stride;
  // A tightly sized buffer may omit the final record's unused stride tail.
  // Copy every existing byte, zero only unavailable padding, and never read
  // past length. All declared attributes must be fully present.
  if(!src||avail<last+attributeEnd[k]){gPadSkipped++;return false;}
  NSMutableData *m=[NSMutableData dataWithLength:records*stride];
  auto *dst=(uint8_t *)m.mutableBytes;
  memcpy(dst,src,std::min<uint64_t>(avail,used*stride));
  for(NSUInteger v=used;v<records;v++)memcpy(dst+v*stride,dst+last,stride);
  data[k]=m;
 }
 // Allocate all scratch buffers before touching any encoder binding. Failure
 // falls back to the original draw; existing buffers/bindings are unchanged.
 for(unsigned k=0;k<31;k++)if(data[k].length>4096) {
  scratch[k]=(NBBuffer *)[gDeviceObject newBufferWithBytes:data[k].bytes length:data[k].length options:MTLResourceStorageModeShared];
  if(!scratch[k]){gPadSkipped++;return false;}
 }
 bool ok=true;
 for(unsigned k=0;k<31;k++)if(data[k]&&ok) {
  if(scratch[k]) {
   [self.commandBuffer own:scratch[k]];
   ok=[self check:PLJ110ENC(nmb_encoder_set_buffer(self.handle,1,scratch[k].handle,0,k)) what:"pad vertex scratch binding"];
  } else ok=[self check:PLJ110ENC(nmb_encoder_set_bytes(self.handle,1,data[k].bytes,data[k].length,k)) what:"pad vertex binding"];
 }
 if(ok)ok=[self check:PLJ110ENC(nmb_render_draw(self.handle,t,(uint32_t)s,(uint32_t)padN,(uint32_t)i,(uint32_t)b)) what:"drawPrimitives (padded)"];
 for(unsigned k=0;k<31;k++)if(data[k]) {
  const bool restored=_padBuf[k]?PLJ110ENC(nmb_encoder_set_buffer(self.handle,1,[_padBuf[k] handle],_padOff[k],k)):
   PLJ110ENC(nmb_encoder_set_bytes(self.handle,1,_padBytes[k].bytes,_padBytes[k].length,k));
  // Restore every binding even after a failure; never submit a later draw
  // with stale padded data just because the restore error was ignored.
  if(![self check:restored what:"restore padded vertex binding"])ok=false;
 }
 if(!ok)return true;
 const uint64_t done=++gPadDone;
 const bool firstLarge=n>96&&++gPadLarge==1;
 const bool firstStarted=s&&++gPadStarted==1;
 const bool firstInstanced=i>1&&++gPadInstanced==1;
 if(done==1||!(done&16383)||firstLarge||firstStarted||firstInstanced)
  NSLog(@"PLJ110 PAD: padded=%llu skipped=%llu large=%llu started=%llu instanced=%llu last=%llu->%llu start=%llu instances=%llu",
   (unsigned long long)done,(unsigned long long)gPadSkipped.load(),(unsigned long long)gPadLarge.load(),
   (unsigned long long)gPadStarted.load(),(unsigned long long)gPadInstanced.load(),
   (unsigned long long)n,(unsigned long long)padN,(unsigned long long)s,(unsigned long long)i);
 return true;
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
 [self traceDraw:t start:s count:n indices:nil offset:0 indexType:MTLIndexTypeUInt16 baseVertex:0 instances:i baseInstance:b];
 gDraws++;self.commandBuffer->encodedWork.draws++;
 if(!self.commandBuffer.traceFrameReplaying&&[self plj110PadDraw:t start:s count:n instances:i baseInstance:b])return;
 [self check:PLJ110ENC(nmb_render_draw(self.handle,t,(uint32_t)s,(uint32_t)n,(uint32_t)i,(uint32_t)b)) what:"drawPrimitives"];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i {
 [self drawPrimitives:t vertexStart:s vertexCount:n instanceCount:i baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n {
 [self drawPrimitives:t vertexStart:s vertexCount:n instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o
                instanceCount:(NSUInteger)i baseVertex:(NSInteger)v baseInstance:(NSUInteger)bi {
 if(![(id)b isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign index buffer"];return;}
 [self.commandBuffer own:b];
 [self traceDraw:t start:0 count:n indices:(NBBuffer *)b offset:o indexType:k baseVertex:v instances:i baseInstance:bi];
 gDraws++;self.commandBuffer->encodedWork.draws++;
 [self check:PLJ110ENC(nmb_render_draw_indexed(self.handle,t,(uint32_t)n,k,[(NBBuffer *)b handle],o,(uint32_t)i,(int32_t)v,(uint32_t)bi)) what:"drawIndexedPrimitives"];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o
                instanceCount:(NSUInteger)i {
 [self drawIndexedPrimitives:t indexCount:n indexType:k indexBuffer:b indexBufferOffset:o instanceCount:i baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o {
 [self drawIndexedPrimitives:t indexCount:n indexType:k indexBuffer:b indexBufferOffset:o instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)s {[self residentResource:r usage:u stages:s];}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {[self fence:fence stages:stages update:true];}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {[self fence:fence stages:stages update:false];}
@end

@interface NBBlitEncoder : NBEncoder
@end
@implementation NBBlitEncoder
// The arguments are passed as a plain array: an NSArray literal raises on a nil element, and a nil resource (a refused allocation) must fail the
// command buffer like any invalid argument, not abort the host process.
#define NB_OBJECTS(...) ((__unsafe_unretained id[]){__VA_ARGS__})
- (bool)buffers:(__unsafe_unretained id *)objects count:(size_t)count {
 for(size_t i=0;i<count;i++)if(![objects[i] isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"missing or foreign blit buffer"];return false;}
 for(size_t i=0;i<count;i++)[self.commandBuffer own:objects[i]];
 return true;
}
- (bool)textures:(__unsafe_unretained id *)objects count:(size_t)count {
 for(size_t i=0;i<count;i++) {
  id o=objects[i];
  if(![o isKindOfClass:[NBTexture class]]){[self.commandBuffer refuse:@"missing or foreign blit texture"];return false;}
  [self.commandBuffer own:o];
  if([(NBTexture *)o surface])[self.commandBuffer.surfaces addObject:o];
 }
 return true;
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)dO size:(NSUInteger)n {
 if(![self buffers:NB_OBJECTS(s,d) count:2])return;
 [self check:PLJ110ENC(nmb_blit_copy_buffer(self.handle,[(NBBuffer *)s handle],so,[(NBBuffer *)d handle],dO,n)) what:"copyFromBuffer:toBuffer:"];
}
- (void)fillBuffer:(id<MTLBuffer>)b range:(NSRange)r value:(uint8_t)v {
 if(![self buffers:NB_OBJECTS(b) count:1])return;
 [self check:PLJ110ENC(nmb_blit_fill_buffer(self.handle,[(NBBuffer *)b handle],r.location,r.location+r.length,v)) what:"fillBuffer"];
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)z
              toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dO {
 if(![self textures:NB_OBJECTS(s,d) count:2])return;
 const uint64_t a[3]={so.x,so.y,so.z},size[3]={z.width,z.height,z.depth},b[3]={dO.x,dO.y,dO.z};
 const bool copied=[self check:PLJ110ENC(nmb_blit_copy_texture(self.handle,[(NBTexture *)s handle],ss,sl,a,size,[(NBTexture *)d handle],ds,dl,b)) what:"copyFromTexture:toTexture:"];
 {NmbTextureDescriptor td=[(NBTexture *)d descriptor];plj110tp_upload("blit-texture-to-texture(dst)",&td,[(NBTexture *)d handle],dO.x,dO.y,z.width,z.height,0,0,copied);
  NmbTextureDescriptor ts=[(NBTexture *)s descriptor];plj110tp_upload("blit-texture-to-texture(src)",&ts,[(NBTexture *)s handle],so.x,so.y,z.width,z.height,0,0,copied);}
}
- (void)copyFromTexture:(id<MTLTexture>)s toTexture:(id<MTLTexture>)d {
 if(![self textures:NB_OBJECTS(s,d) count:2])return;
 const NSUInteger levels=MIN(s.mipmapLevelCount,d.mipmapLevelCount),slices=MIN(s.arrayLength,d.arrayLength);
 for(NSUInteger slice=0;slice<slices;slice++)for(NSUInteger level=0;level<levels;level++) {
  MTLSize size=MTLSizeMake(MAX(s.width>>level,(NSUInteger)1),MAX(s.height>>level,(NSUInteger)1),MAX(s.depth>>level,(NSUInteger)1));
  [self copyFromTexture:s sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size toTexture:d destinationSlice:slice
       destinationLevel:level destinationOrigin:MTLOriginMake(0,0,0)];
 }
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)o sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)image
            sourceSize:(MTLSize)z toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)dO {
 if(![self buffers:NB_OBJECTS(s) count:1] || ![self textures:NB_OBJECTS(d) count:1])return;
 const uint64_t size[3]={z.width,z.height,z.depth},b[3]={dO.x,dO.y,dO.z};
 const bool copied=[self check:PLJ110ENC(nmb_blit_buffer_to_texture(self.handle,[(NBBuffer *)s handle],o,row,image,size,[(NBTexture *)d handle],slice,level,b)) what:"copyFromBuffer:toTexture:"];
 {NmbTextureDescriptor td=[(NBTexture *)d descriptor];plj110tp_upload("blit-buffer-to-texture",&td,[(NBTexture *)d handle],dO.x,dO.y,z.width,z.height,row,o,copied);}
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)z
               toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)image {
 if(![self textures:NB_OBJECTS(s) count:1] || ![self buffers:NB_OBJECTS(d) count:1])return;
 const uint64_t a[3]={so.x,so.y,so.z},size[3]={z.width,z.height,z.depth};
 [self check:PLJ110ENC(nmb_blit_texture_to_buffer(self.handle,[(NBTexture *)s handle],slice,level,a,size,[(NBBuffer *)d handle],o,row,image)) what:"copyFromTexture:toBuffer:"];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)t {
 if(![self textures:NB_OBJECTS(t) count:1])return;
 [self check:PLJ110ENC(nmb_blit_generate_mipmaps(self.handle,[(NBTexture *)t handle])) what:"generateMipmapsForTexture"];
}
- (void)synchronizeResource:(id<MTLResource>)r {
 NmbBuffer *b=nullptr;NmbTexture *t=nullptr;
 if([(id)r isKindOfClass:[NBBuffer class]])b=[(NBBuffer *)r handle];
 else if([(id)r isKindOfClass:[NBTexture class]])t=[(NBTexture *)r handle];
 else{[self.commandBuffer refuse:@"foreign synchronization resource"];return;}
 [self.commandBuffer own:r];[self check:PLJ110ENC(nmb_blit_synchronize_resource(self.handle,b,t)) what:"synchronizeResource"];
}
@end

static void completed(void *context);
static void scheduled(void *context);
// A dispatch queue callback is outside the runtime's own-handler TLS scope.
// Preserve an explicit frontend marker so waiting cannot wait for its own block to return.
static thread_local void *gActiveCommandCallback=nullptr;
struct NBCommandCallbackScope {
 void *previous;
 explicit NBCommandCallbackScope(void *command):previous(gActiveCommandCallback){gActiveCommandCallback=command;}
 ~NBCommandCallbackScope(){gActiveCommandCallback=previous;}
};
static void plj110ScopeAcquire(NBCommandBuffer *cb,NSSet *owners);
static void plj110ScopeRelease(NBCommandBuffer *cb);
@implementation NBCommandBuffer
// MPSCommandBufferImageCache requires persistent per-command-buffer state.
// This is not GPU storage and must not be shared between command buffers.
static char kUserDictionaryKey;
- (id)userDictionary {
 @synchronized(self) {
  NSMutableDictionary *dictionary=objc_getAssociatedObject(self,&kUserDictionaryKey);
  if(!dictionary) {
   dictionary=[NSMutableDictionary dictionary];
   objc_setAssociatedObject(self,&kUserDictionaryKey,dictionary,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  }
  return dictionary;
 }
}
- (instancetype)init {
 if((self=[super init])){_scheduledHandlers=[NSMutableArray array];_completedHandlers=[NSMutableArray array];_surfaces=[NSMutableSet set];_resourceOwners=[NSMutableSet set];_handlers=dispatch_group_create();_schedulingHandlers=dispatch_group_create();}
 if(self){createdUs=nowUs();static std::atomic<uint64_t> next{0};_traceID=++next;plj110FrameSelect(self);}
 return self;
}
- (void)dealloc {[self disown];nmb_command_buffer_release(_handle);}
- (void)own:(id)resource {
 if(!resource)return;
 const NSUInteger before=_resourceOwners.count;
 [_resourceOwners addObject:resource];
 if(_resourceOwners.count!=before && [resource isKindOfClass:[NBObject class]])[(NBObject *)resource purgeHold:YES];
}
// The command buffer completed, was refused, or was released without a commit. A failed command whose ownership is uncertain is
// retained (finish) and never reaches here: its resources stay held.
- (void)disown {
 for(id resource in _resourceOwners)if([resource isKindOfClass:[NBObject class]])[(NBObject *)resource purgeHold:NO];
 [_resourceOwners removeAllObjects];
}
- (id<MTLCommandQueue>)commandQueue {return (id<MTLCommandQueue>)_queue;}
- (BOOL)retainedReferences {return YES;}
// Protected content is not supported (the runtime's AppleOnlyCall::SetProtectionOptions takes Metal's default only): any other option fails
// the command buffer.
- (uint64_t)protectionOptions {return 0;}
- (void)setProtectionOptions:(uint64_t)options {if(options)[self refuse:[NSString stringWithFormat:@"protection options 0x%llx",options]];}
- (void)refuse:(NSString *)what {
 if(!self.encodeFailure){self.encodeFailure=what;NBLOG(@"native-metal: command buffer refused: %@",what);}
}
- (MTLCommandBufferStatus)status {
 if(self.failedLocally)return MTLCommandBufferStatusError;
 return (MTLCommandBufferStatus)nmb_command_buffer_status(_handle);
}
- (NSError *)error {
 if(self.failedLocally)return nbError(self.encodeFailure);
 if(self.status!=MTLCommandBufferStatusError)return nil;
 char text[512]={};nmb_command_buffer_error(_handle,text,sizeof text);
 return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:(NSInteger)nmb_command_buffer_error_code(_handle)
  userInfo:@{NSLocalizedDescriptionKey:[NSString stringWithUTF8String:text]?:@"GPU command failed"}];
}
// Debug groups and cache hints name work for tools and the driver's caches; they change nothing the GPU computes here.
- (void)pushDebugGroup:(NSString *)name {(void)name;}
- (void)popDebugGroup {}
- (void)encodeCacheHintTag:(uint64_t)tag resourceGroups:(const id __unsafe_unretained [])groups count:(NSUInteger)count {(void)tag;(void)groups;(void)count;}
- (void)encodeCacheHintFinalize:(uint64_t)tag resourceGroups:(const id __unsafe_unretained [])groups count:(NSUInteger)count {(void)tag;(void)groups;(void)count;}
// The kernel driver's own submission times are not recorded: 0 is Metal's answer where they are unavailable.
- (CFTimeInterval)kernelStartTime {return nmb_command_buffer_kernel_time(self.handle,false);}
- (CFTimeInterval)kernelEndTime {return nmb_command_buffer_kernel_time(self.handle,true);}
- (BOOL)commitAndWaitUntilSubmitted {[(id<MTLCommandBuffer>)self commit];[self waitUntilScheduled];return !self.failedLocally;}
- (CFTimeInterval)GPUStartTime {return nmb_command_buffer_gpu_time(_handle,false);}
- (CFTimeInterval)GPUEndTime {return nmb_command_buffer_gpu_time(_handle,true);}
- (id)encoder:(NBEncoder *)encoder handle:(NmbEncoder *)handle what:(NSString *)what {
 if(self.committed){[self refuse:[what stringByAppendingString:@" after commit"]];return nil;}
 // RenderBox caches encoder IMPs. Returning nil after an encoding refusal made
 // it call address zero in UniXNU; return a typed refusing object instead. Its
 // buffer remains failed and is never submitted as successful GPU work.
 if(!handle){[self refuse:[NSString stringWithFormat:@"%@: %@",what,lastError()]];encoder.commandBuffer=self;return encoder;}
 encoder.handle=handle;encoder.commandBuffer=self;return encoder;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
 return [self encoder:[NBComputeEncoder new] handle:self.committed?nullptr:PLJ110ENC(nmb_compute_encoder_new(_handle)) what:@"computeCommandEncoder"];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type {
 if(type!=MTLDispatchTypeSerial){[self refuse:@"concurrent compute dispatch"];return nil;}
 return [self computeCommandEncoder];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
 gBlits++;encodedWork.blits++;
 return [self encoder:[NBBlitEncoder new] handle:self.committed?nullptr:PLJ110ENC(nmb_blit_encoder_new(_handle)) what:@"blitCommandEncoder"];
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
 if(!d){[self refuse:@"nil render pass descriptor"];return nil;}
 for(NSUInteger i=0;i<4;i++)if(d.sampleBufferAttachments[i].sampleBuffer){[self refuse:@"render counter sample attachments unavailable"];return nil;}
 if(d.rasterizationRateMap){[self refuse:@"rasterization rate maps unavailable in frontend"];return nil;}
 NSUInteger positionCount=[d getSamplePositions:nullptr count:0];
 if(positionCount>32){[self refuse:@"sample position count exceeds descriptor capacity"];return nil;}
 MTLSamplePosition positions[32]={};
 if(positionCount && [d getSamplePositions:positions count:positionCount]!=positionCount){[self refuse:@"sample position descriptor changed while copying"];return nil;}
 NmbRenderPassDescriptor pass={};
 pass.sample_positions=positionCount?&positions[0].x:nullptr;pass.sample_position_count=positionCount;
 {
  id<MTLTexture> first=d.colorAttachments[0].texture;
  if(first) {
   const uint64_t pixels=(uint64_t)first.width*first.height;
   gPasses++;gPassPixels+=pixels;encodedWork.passes++;encodedWork.pixels+=pixels;
   uint64_t seen=gBiggestPass.load();while(pixels>seen && !gBiggestPass.compare_exchange_weak(seen,pixels)){}
   if(pixels>=2000000)gFullScreenPasses++;
  }
 }
 auto attachment=[&](MTLRenderPassAttachmentDescriptor *a,NmbPassAttachment &out)->bool {
  if(!a.texture)return !a.resolveTexture;
  if(![(id)a.texture isKindOfClass:[NBTexture class]])return false;
  NBTexture *texture=(NBTexture *)a.texture;if(texture.surface)[_surfaces addObject:texture];
  [self own:texture];
  out.texture=texture.handle;out.level=a.level;out.slice=a.slice;out.depth_plane=a.depthPlane;out.load=a.loadAction;out.store=a.storeAction;
  out.store_options=a.storeActionOptions;
  if(a.resolveTexture){
   if(![(id)a.resolveTexture isKindOfClass:[NBTexture class]])return false;
   NBTexture *resolve=(NBTexture *)a.resolveTexture;[self own:resolve];if(resolve.surface)[_surfaces addObject:resolve];
   out.resolve=resolve.handle;out.resolve_level=a.resolveLevel;out.resolve_slice=a.resolveSlice;out.resolve_depth_plane=a.resolveDepthPlane;
  }
  return true;
 };
 for(unsigned i=0;i<8;i++) {
  MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
  if(!attachment(c,pass.colors[i])){[self refuse:@"foreign color attachment"];return nil;}
  pass.colors[i].clear[0]=c.clearColor.red;pass.colors[i].clear[1]=c.clearColor.green;pass.colors[i].clear[2]=c.clearColor.blue;pass.colors[i].clear[3]=c.clearColor.alpha;
 }
 if(!attachment(d.depthAttachment,pass.depth) || !attachment(d.stencilAttachment,pass.stencil)){[self refuse:@"foreign depth/stencil attachment"];return nil;}
 pass.depth.clear[0]=d.depthAttachment.clearDepth;pass.stencil.clear[0]=d.stencilAttachment.clearStencil;
 pass.depth.resolve_filter=d.depthAttachment.depthResolveFilter;pass.stencil.resolve_filter=d.stencilAttachment.stencilResolveFilter;
 pass.width=d.renderTargetWidth;pass.height=d.renderTargetHeight;pass.array_length=d.renderTargetArrayLength;pass.samples=d.defaultRasterSampleCount;
 if(d.visibilityResultBuffer) {
  if(![(id)d.visibilityResultBuffer isKindOfClass:[NBBuffer class]]){[self refuse:@"foreign visibility result buffer"];return nil;}
  [self own:d.visibilityResultBuffer];
  pass.visibility=[(NBBuffer *)d.visibilityResultBuffer handle];
 }
 NBRenderEncoder *encoder=[self encoder:[NBRenderEncoder new] handle:self.committed?nullptr:PLJ110ENC(nmb_render_encoder_new(_handle,&pass)) what:@"renderCommandEncoder"];
 if(captureOptions().inputs||captureOptions().tracksGeometry()) {
 NSMutableString *trace=[NSMutableString stringWithFormat:@"requested=%llux%llu",(unsigned long long)pass.width,(unsigned long long)pass.height];
 for(unsigned i=0;i<8;i++)if(d.colorAttachments[i].texture) {
  MTLRenderPassColorAttachmentDescriptor *a=d.colorAttachments[i];NBTexture *t=(NBTexture *)a.texture;
  const uint64_t parent=[(id)t.parent isKindOfClass:[NBTexture class]]?[(NBTexture *)t.parent traceID]:0;
  [trace appendFormat:@" c%u=%llu/%llu/%llux%llu/m%llu/s%llu/load%llu/store%llu/resolve%llu/surface%u/parent%llu",i,(unsigned long long)t.traceID,(unsigned long long)t.pixelFormat,(unsigned long long)t.width,(unsigned long long)t.height,(unsigned long long)a.level,(unsigned long long)a.slice,(unsigned long long)a.loadAction,(unsigned long long)a.storeAction,(unsigned long long)([(id)a.resolveTexture isKindOfClass:[NBTexture class]]?[(NBTexture *)a.resolveTexture traceID]:0),t.surface?IOSurfaceGetID(t.surface):0,(unsigned long long)parent];
 }
 if(d.depthAttachment.texture) {
  NBTexture *z=(NBTexture *)d.depthAttachment.texture;
  [trace appendFormat:@" z=%llu/%llu/%llux%llu/load%llu/store%llu/surface%u",(unsigned long long)z.traceID,(unsigned long long)z.pixelFormat,(unsigned long long)z.width,(unsigned long long)z.height,(unsigned long long)d.depthAttachment.loadAction,(unsigned long long)d.depthAttachment.storeAction,z.surface?IOSurfaceGetID(z.surface):0];
 }
 if(d.stencilAttachment.texture) {
  NBTexture *s=(NBTexture *)d.stencilAttachment.texture;
  [trace appendFormat:@" st=%llu/%llu/load%llu/store%llu/surface%u",(unsigned long long)s.traceID,(unsigned long long)s.pixelFormat,(unsigned long long)d.stencilAttachment.loadAction,(unsigned long long)d.stencilAttachment.storeAction,s.surface?IOSurfaceGetID(s.surface):0];
 }
 encoder.tracePass=trace;
 if(captureOptions().frame) {
  NSMutableArray *attachments=[NSMutableArray array],*states=[NSMutableArray array];
  for(unsigned i=0;i<8;i++) {
   MTLRenderPassColorAttachmentDescriptor *a=d.colorAttachments[i];
   [attachments addObject:a.texture?:(id)[NSNull null]];
   [states addObject:@{@"load":@(a.loadAction),@"store":@(a.storeAction),@"level":@(a.level),@"slice":@(a.slice)}];
  }
  encoder.traceAttachments=attachments;
  encoder.traceAttachmentState=states;
 }
 MTLRenderPassColorAttachmentDescriptor *c0=d.colorAttachments[0];
 if(captureOptions().pixels && c0.texture)encoder.tracePixelOutput=@{@"texture":c0.texture,@"level":@(c0.level),@"slice":@(c0.slice),@"depth":@(c0.depthPlane),@"store":@(c0.storeAction)};
 }
 return (id<MTLRenderCommandEncoder>)encoder;
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {if(block)@synchronized(self){[_scheduledHandlers addObject:[block copy]];}}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {if(block)@synchronized(self){[_completedHandlers addObject:[block copy]];}}
- (void)enqueue {}
- (void)event:(id<MTLEvent>)event value:(uint64_t)value signal:(bool)signal {
 if(![(id)event isKindOfClass:[NBEvent class]]){[self refuse:@"foreign event"];return;}
 if(self.committed){[self refuse:@"event encoded after commit"];return;}
 NmbEvent *handle=[(NBEvent *)event handle];
 if(!(signal?nmb_command_buffer_signal_event(_handle,handle,value):nmb_command_buffer_wait_event(_handle,handle,value)))
  [self refuse:[NSString stringWithFormat:@"%s: %@",signal?"encodeSignalEvent":"encodeWaitForEvent",lastError()]];
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {[self event:event value:value signal:true];}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {[self event:event value:value signal:false];}
// The runtime has submitted the work. Deliver scheduling without waiting for GPU completion.
- (void)didSchedule {
 {
  const uint64_t took=nowUs()-self.committedUs;
  gTimeQueue.add(self.committedUs);
  std::lock_guard<std::mutex> lock(gCommitLock);
  CommitRecord &r=gCommitRing[self.commitIndex%32];
  if(r.index==self.commitIndex)r.scheduledUs=took;
 }
 NSArray *handlers;
 @synchronized(self){
  _schedulingDelivered=YES;handlers=[_scheduledHandlers copy];[_scheduledHandlers removeAllObjects];
 }
 void (^run)(void)=^{
  NBCommandCallbackScope scope((__bridge void *)self);
  for(MTLCommandBufferHandler block in handlers)block((id<MTLCommandBuffer>)self);
  dispatch_group_leave(self->_schedulingHandlers);
 };
 // Run on the runtime's scheduled-handler thread, preserving its ordering and own-wait
 // deadlock checks. The queue's completionQueue routes completed handlers only.
 run();
}
// After completion (or a refusal): invalidate the CPU's view of imported surfaces, then completed handlers, once.
- (void)finish {
 // Completion or refusal ends the GPU-visible interval exactly once. Memory is
 // still freed by its owner; this only closes the Buffer Manager's GPU state.
 if(self.bufferRefsHeld) {
  self.bufferRefsHeld=NO;
  for(id r in _resourceOwners) {
   if([r isKindOfClass:[NBBuffer class]])plj110_buffer_gpu_release(bufferKey([(NBBuffer *)r handle]));
   else if([r isKindOfClass:[NBTexture class]])plj110_buffer_gpu_release(bufferKey([(NBTexture *)r handle]));
  }
 }
 // Cache ownership transfers in the native kernel after confirmed group suspension
 // and AS detach. Never flush user mappings while DMA ownership may be uncertain.
 const bool safeRelease=self.failedLocally || nmb_command_buffer_status(_handle)==MTLCommandBufferStatusCompleted ||
  nmb_command_buffer_unsubmitted_oom(_handle);
 if(safeRelease){
  plj110ScopeRelease(self);   // after completion: the kernel's post maintenance of this job is done
  [_surfaces removeAllObjects];[self disown];
  @synchronized(gInFlight){[gInFlight removeObject:self];}
 }else NBLOG(@"native-metal: failed GPU command retained with its IOSurfaces;ownership uncertain");
 NSArray *completedHandlers;
 @synchronized(self){
  // A frontend refusal or a failed submission never scheduled. Unblock its waiter without inventing a scheduled event.
  if(!_schedulingDelivered){_schedulingDelivered=YES;[_scheduledHandlers removeAllObjects];dispatch_group_leave(_schedulingHandlers);}
  completedHandlers=[_completedHandlers copy];[_completedHandlers removeAllObjects];
 }
 void (^run)(void)=^{
  NBCommandCallbackScope scope((__bridge void *)self);
  for(MTLCommandBufferHandler block in completedHandlers)block((id<MTLCommandBuffer>)self);
  dispatch_group_leave(self->_handlers);
 };
 dispatch_queue_t queue=_queue.completionQueue;
 if(queue)dispatch_async(queue,run);else run();
}
/* PLJ110 metrics (rev252bv, logging only): which IOSurfaces each committed command buffer references, to size a
   per-job cache-maintenance scope against the kernel's full fallback (PLJ110 RENDER cache-reach import_pre_avg, which
   cleans every imported BO mapped in the process on every job). Surfaces come from _resourceOwners: textures on an
   IOSurface and buffers whose Buffer Manager record names a surface. heap_cbs counts command buffers with useHeap
   (their heap members are not enumerated here, so for those the list may be incomplete). */
/* Cache scope per command buffer: acquire every registered import it references;
   pin everything (HoldAll) when it references a surface whose import is not
   registered here or a heap whose members are not enumerated. */
static void plj110ScopeAcquire(NBCommandBuffer *cb,NSSet *owners) {
 if(gScopeOff.load(std::memory_order_relaxed))return;
 static Class heapClass=objc_getClass("NBHeap");
 std::vector<std::pair<uint64_t,uint64_t>> ranges;bool holdAll=false;
 auto add=[&](NBBuffer *b){if(b.scopeBytes)ranges.emplace_back(b.scopeBase,b.scopeBytes);};
 for(id r in owners) {
  if([r isKindOfClass:[NBBuffer class]]) {
   NBBuffer *b=(NBBuffer *)r;
   if(b.scopeBytes)add(b);else if(bufferSurfaceID(b.handle))holdAll=true;
  }else if([r isKindOfClass:[NBTexture class]]) {
   NBTexture *x=(NBTexture *)r;
   if(x.buffer.scopeBytes&&!x.surface){add(x.buffer);continue;}   // texture over a registered no-copy buffer
   if(!x.surface)continue;
   // rev252by: acquire by the surface's own import address whether or not its
   // registration succeeded (the kernel matches by address and keeps a
   // placeholder), so no registered range can cover a referenced surface.
   if(x.buffer.scopeBytes){add(x.buffer);continue;}
   const uint64_t base=(uint64_t)(uintptr_t)IOSurfaceGetBaseAddress(x.surface),page=(uint64_t)getpagesize();
   const uint64_t bytes=((uint64_t)IOSurfaceGetAllocSize(x.surface)+page-1)&~(page-1);
   if(base&&bytes)ranges.emplace_back(base,bytes);else holdAll=true;
  }else if(heapClass&&[r isKindOfClass:heapClass])holdAll=true;
 }
 std::sort(ranges.begin(),ranges.end());ranges.erase(std::unique(ranges.begin(),ranges.end()),ranges.end());
 NSMutableData *held=[NSMutableData data];
 for(auto &v:ranges) {
  if(scopeCall(NBScopeAcquire,v.first,v.second)){uint64_t pair[2]={v.first,v.second};[held appendBytes:pair length:sizeof(pair)];}
  else holdAll=true;   // table full or no client: never leave a referenced range unacquired
 }
 cb.scopeRanges=held;
 cb.scopeHoldAll=holdAll&&scopeCall(NBScopeHoldAll,0,0);
}
static void plj110ScopeRelease(NBCommandBuffer *cb) {
 NSData *held=cb.scopeRanges;cb.scopeRanges=nil;
 const uint64_t *pairs=(const uint64_t *)held.bytes;
 for(NSUInteger i=0;i+1<held.length/sizeof(uint64_t);i+=2)nmb_cache_scope(NBScopeRelease,pairs[i],pairs[i+1]);
 if(cb.scopeHoldAll){cb.scopeHoldAll=NO;nmb_cache_scope(NBScopeReleaseAll,0,0);}
}
static std::mutex gSurfaceUseLock;
static struct {
 uint64_t cbs,cbsWithSurfaces,surfaces,surfacesMax,bytes,bytesMax,textureRefs,bufferRefs,heapCbs;
 std::unordered_map<uint32_t,uint64_t> unionBytes;
} gSurfaceUse;
static void plj110SurfaceUseNote(NSSet *owners) {
 static Class heapClass=objc_getClass("NBHeap");
 std::unordered_map<uint32_t,uint64_t> mine;
 uint64_t textureRefs=0,bufferRefs=0;bool heap=false;
 for(id r in owners) {
  if([r isKindOfClass:[NBTexture class]]) {
   IOSurfaceRef s=[(NBTexture *)r surface];
   if(s){textureRefs++;mine[IOSurfaceGetID(s)]=IOSurfaceGetAllocSize(s);}
  }else if([r isKindOfClass:[NBBuffer class]]) {
   const uint64_t id_=bufferSurfaceID([(NBBuffer *)r handle]);
   if(id_){bufferRefs++;mine[(uint32_t)id_]=[(NBBuffer *)r length];}
  }else if(heapClass&&[r isKindOfClass:heapClass])heap=true;
 }
 uint64_t bytes=0;for(auto &kv:mine)bytes+=kv.second;
 std::lock_guard<std::mutex> lock(gSurfaceUseLock);
 auto &u=gSurfaceUse;
 u.cbs++;if(!mine.empty())u.cbsWithSurfaces++;
 u.surfaces+=mine.size();u.surfacesMax=std::max<uint64_t>(u.surfacesMax,mine.size());
 u.bytes+=bytes;u.bytesMax=std::max(u.bytesMax,bytes);
 u.textureRefs+=textureRefs;u.bufferRefs+=bufferRefs;if(heap)u.heapCbs++;
 for(auto &kv:mine)u.unionBytes[kv.first]=kv.second;
}
static void plj110SurfaceUseLog(uint64_t windowMs) {
 uint64_t liveImports=0,liveBytes=0;
 {
  std::lock_guard<std::mutex> lock(gSurfaceImportLock);
  for(NSValue *key in gSurfaceImports.keyEnumerator.allObjects) {
   if(![gSurfaceImports objectForKey:key])continue;
   struct {uint64_t identity,address,bytes;} k;[key getValue:&k];
   liveImports++;liveBytes+=k.bytes;
  }
 }
 std::lock_guard<std::mutex> lock(gSurfaceUseLock);
 auto &u=gSurfaceUse;
 uint64_t unionAll=0;for(auto &kv:u.unionBytes)unionAll+=kv.second;
 NBLOG(@"PLJ110 FRONTEND surfaces: window_ms=%llu command_buffers=%llu with_surfaces=%llu per_cb_avg=%llu per_cb_max=%llu per_cb_kib_avg=%llu per_cb_kib_max=%llu window_union=%zu window_union_kib=%llu tex_refs=%llu buf_refs=%llu heap_cbs=%llu live_imports=%llu live_import_kib=%llu;referenced IOSurfaces per command buffer vs process imports (cache view)",
  (unsigned long long)windowMs,(unsigned long long)u.cbs,(unsigned long long)u.cbsWithSurfaces,
  (unsigned long long)(u.cbs?u.surfaces/u.cbs:0),(unsigned long long)u.surfacesMax,
  (unsigned long long)(u.cbs?u.bytes/u.cbs/1024:0),(unsigned long long)(u.bytesMax/1024),
  u.unionBytes.size(),(unsigned long long)(unionAll/1024),(unsigned long long)u.textureRefs,(unsigned long long)u.bufferRefs,
  (unsigned long long)u.heapCbs,(unsigned long long)liveImports,(unsigned long long)(liveBytes/1024));
 u.cbs=u.cbsWithSurfaces=u.surfaces=u.surfacesMax=u.bytes=u.bytesMax=u.textureRefs=u.bufferRefs=u.heapCbs=0;
 u.unionBytes.clear();
}
/* PLJ110 metrics: about every 2 s (checked at a successful commit), log how long command buffers took
   from commit to the runtime's vkQueueSubmit return (the kernel enqueue point) for the batch that
   ends each one, group or alone, once per command buffer (runtime patch 0026). The window is the
   real time since the last line; commits run on several threads, so one thread claims it. */
static void plj110SubmitTimingLog(void) {
 static std::atomic<uint64_t> last{0};
 const uint64_t now=nowUs();
 uint64_t prev=last.load(std::memory_order_relaxed);
 if(prev==0){last.compare_exchange_strong(prev,now);return;}
 if(now-prev<2000000)return;
 if(!last.compare_exchange_strong(prev,now))return;
 uint64_t cbs=0,sum=0,max=0;
 if(!nmb_plj110_submit_timing(&cbs,&sum,&max))return;
 plj110SurfaceUseLog((now-prev)/1000);
 NBLOG(@"PLJ110 FRONTEND commit->submit: window_ms=%llu command_buffers=%llu avg_us=%llu max_us=%llu;commit to vkQueueSubmit return of the batch ending each command buffer, per process",
  (unsigned long long)((now-prev)/1000),(unsigned long long)cbs,(unsigned long long)(cbs?sum/cbs/1000:0),(unsigned long long)(max/1000));
 if(plj110TelemetryEnabled()) {
  const uint64_t ns=gEncNs.exchange(0),calls=gEncCalls.exchange(0),mx=gEncMaxNs.exchange(0);
  const uint64_t ou=gOpenUs.exchange(0),oc=gOpenCbs.exchange(0),om=gOpenMaxUs.exchange(0);
  NBLOG(@"PLJ110 FRONTEND encode: window_ms=%llu cbs=%llu calls=%llu encode_us=%llu per_cb_us=%llu max_call_us=%llu open_avg_us=%llu open_max_us=%llu;CPU inside runtime encode calls, and command buffer creation->commit wall time (plj110t)",
   (unsigned long long)((now-prev)/1000),(unsigned long long)oc,(unsigned long long)calls,(unsigned long long)(ns/1000),
   (unsigned long long)(oc?ns/oc/1000:0),(unsigned long long)(mx/1000),(unsigned long long)(oc?ou/oc:0),(unsigned long long)om);
 }
}
- (void)commit {
 if(self.committed){NBLOG(@"native-metal: commit twice");return;}
 if(plj110TelemetryEnabled() && createdUs) {const uint64_t open=nowUs()-createdUs;gOpenUs.fetch_add(open,std::memory_order_relaxed);gOpenCbs.fetch_add(1,std::memory_order_relaxed);plj110EncMax(gOpenMaxUs,open);}
 if(self.traceFrameReplays.count)plj110FrameReplay(self);
 if(self.traceFrame)plj110FrameFlush(self);
 self.committed=YES;
 self.committedUs=nowUs();
 // Mark the GPU-visible lifetime before submission. The frontend's completion
 // or refusal path releases it; the Buffer Manager only records the interval.
 if(!self.encodeFailure) {
  for(id r in _resourceOwners) {
   if([r isKindOfClass:[NBBuffer class]])self.bufferRefsHeld|=plj110_buffer_gpu_acquire(bufferKey([(NBBuffer *)r handle]));
   else if([r isKindOfClass:[NBTexture class]])self.bufferRefsHeld|=plj110_buffer_gpu_acquire(bufferKey([(NBTexture *)r handle]));
  }
  // Before submission: after it, completion may clear _resourceOwners on another thread.
  plj110SurfaceUseNote(_resourceOwners);
  plj110ScopeAcquire(self,_resourceOwners);
 }
 {
  std::lock_guard<std::mutex> lock(gCommitLock);
  // Assign once under the same lock as publication. A concurrent commit cannot reuse this index.
  const uint32_t index=(uint32_t)(gCommits.fetch_add(1)+1);self.commitIndex=index;
  if(self.traceGraphUsed)NBLOG(@"PLJ110 GRAPH COMMIT: cb=%llu commit=%u",(unsigned long long)self.traceID,index);
  if(self.traceGeometryUsed)NSLog(@"PLJ110 GEOM COMMIT: cb=%llu commit=%u uptime_us=%llu",(unsigned long long)self.traceID,index,(unsigned long long)self.committedUs);
 CommitRecord &r=gCommitRing[index%32];
 r={};r.index=index;r.committedUs=self.committedUs;r.ageUs=self.committedUs-createdUs;r.work=encodedWork;
 /* rev252cn diagnostics: per-commit draw/pass counts, correlated offline with
  * the kernel's PLJ110 RENDER timing wait_us to size the per-draw GPU cost. */
 {
  static std::atomic<uint64_t> gCommitWorkLogged;
  const uint64_t logged=gCommitWorkLogged.fetch_add(1)+1;
  if(logged<=24||!(logged&511))
   NSLog(@"PLJ110 COMMIT WORK: commit=%u draws=%u passes=%u pixels=%llu dispatches=%u blits=%u",
    index,encodedWork.draws,encodedWork.passes,(unsigned long long)encodedWork.pixels,
    encodedWork.dispatches,encodedWork.blits);
 }
 }
 dispatch_group_enter(_handlers);
 dispatch_group_enter(_schedulingHandlers);
 @synchronized(gInFlight){
  [gInFlight addObject:self];
  const uint64_t depth=gInFlight.count,seen=gInFlightMax.load();
  if(depth>seen)gInFlightMax.store(depth);
 }
 if(!self.encodeFailure) {
  // Native submission performs cache handoff under exclusive GPU ownership.
  // Completion owns this reference; the runtime orders the non-owning scheduled callback before it.
  void *context=(__bridge_retained void *)self;
  const uint64_t submitBegan=nowUs();
  const bool submitted=nmb_command_buffer_on_completed(_handle,completed,context) &&
     nmb_command_buffer_on_scheduled(_handle,scheduled,context) && nmb_command_buffer_commit(_handle);
  gTimeSubmit.add(submitBegan);
  if(submitted){plj110SubmitTimingLog();return;}
  (void)CFBridgingRelease(context);   // refused registration/commit cannot call the registered handlers
  [self refuse:[@"commit: " stringByAppendingString:lastError()]];
 }
 self.failedLocally=YES;gCommitFailures++;
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),^{[self finish];});
}
- (void)waitUntilCompleted {
 if(!self.committed)return;
 const uint64_t began=nowUs();
 if(gActiveCommandCallback==(__bridge void *)self){NBLOG(@"native-metal: waitUntilCompleted refused from own callback");return;}
 if(!self.failedLocally && nmb_command_buffer_wait(_handle,0)!=0){NBLOG(@"native-metal: waitUntilCompleted refused: %@",lastError());return;}
 dispatch_group_wait(_handlers,DISPATCH_TIME_FOREVER);
 gTimeWaitCompleted.add(began);
}
- (void)waitUntilScheduled {
 if(!self.committed)return;
 const uint64_t began=nowUs();
 if(gActiveCommandCallback==(__bridge void *)self){NBLOG(@"native-metal: waitUntilScheduled refused from own callback");return;}
 if(!self.failedLocally && !nmb_command_buffer_wait_scheduled(_handle)){
  NBLOG(@"native-metal: waitUntilScheduled refused: %@",lastError());return;
 }
 dispatch_group_wait(_schedulingHandlers,DISPATCH_TIME_FOREVER);
 gTimeWaitScheduled.add(began);
}
@end
static void scheduled(void *context) {[(__bridge NBCommandBuffer *)context didSchedule];}
// The runtime's completion: the command buffer's own reference, taken at commit, is given back here.
static void completed(void *context) {
 gCompleted++;
 plj110frame::noteCompletion(nowUs());
 if(plj110TelemetryEnabled() && gCompleted.load()%kTelemetryCommits==0)
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{emitTelemetry();});
 NBCommandBuffer *commandBuffer=(__bridge_transfer NBCommandBuffer *)context;
 {
  const uint64_t took=nowUs()-commandBuffer.committedUs;
  gTimeEncodeToCommit.record(took);
  std::lock_guard<std::mutex> lock(gCommitLock);
  CommitRecord &r=gCommitRing[commandBuffer.commitIndex%32];
  if(r.index==commandBuffer.commitIndex)r.callbackUs=took;
 }
 if(commandBuffer.traceGraphUsed)NBLOG(@"PLJ110 GRAPH COMPLETE: cb=%llu commit=%u status=%llu",(unsigned long long)commandBuffer.traceID,commandBuffer.commitIndex,(unsigned long long)nmb_command_buffer_status(commandBuffer.handle));
 if(commandBuffer.traceGeometryUsed)NSLog(@"PLJ110 GEOM COMPLETE: cb=%llu commit=%u status=%llu",(unsigned long long)commandBuffer.traceID,commandBuffer.commitIndex,(unsigned long long)nmb_command_buffer_status(commandBuffer.handle));
 [commandBuffer finish];
}

@implementation NBQueue
- (void)dealloc {nmb_queue_release(_handle);}
- (id<MTLCommandBuffer>)commandBuffer {
 NmbCommandBuffer *handle=nmb_command_buffer_new(_handle);
 if(!handle){NBLOG(@"native-metal: commandBuffer refused: %@",lastError());return nil;}
 NBCommandBuffer *commandBuffer=[NBCommandBuffer new];commandBuffer.handle=handle;commandBuffer.queue=self;return (id<MTLCommandBuffer>)commandBuffer;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {return [self commandBuffer];}
- (void)setSubmissionQueue:(dispatch_queue_t)queue {(void)queue;}   // submission happens on the caller's thread here
// setCompletionQueue: is the property's setter.
// GPU priorities are not applied (one hardware queue): reported as not applied.
- (NSUInteger)getGPUPriority {return 1;}
- (NSUInteger)getBackgroundGPUPriority {return 3;}
- (BOOL)setGPUPriority:(NSUInteger)priority {(void)priority;return NO;}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {(void)priority;return NO;}
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)d {(void)d;return [self commandBuffer];}
@end

// ---- the device ----
template <typename T> static T failWith(NSError **error,NSString *what,T value) {
 noteProblem([NSString stringWithFormat:@"%@: %@",what,lastError()]);
 if(error)*error=nbError([NSString stringWithFormat:@"%@: %@",what,lastError()]);
 return value;
}
// A render pipeline descriptor in the bridge's form; false, with the error, for a function of another device.
struct NBRenderDescriptor : NmbRenderPipelineDescriptor {std::vector<NmbFunction *> linked[4];};
static bool linkedHandles(NSArray<id<MTLFunction>> *functions,std::vector<NmbFunction *> &out) {
 for(id<MTLFunction> f in functions) {
  if(![(id)f isKindOfClass:[NBFunction class]] || ![(NBFunction *)f handle])return false;
  out.push_back([(NBFunction *)f handle]);
 }
 return true;
}
static bool renderDescriptor(MTLRenderPipelineDescriptor *d,NBRenderDescriptor *p,NSError **error) {
 if(![(id)d.vertexFunction isKindOfClass:[NBFunction class]] || (d.fragmentFunction && ![(id)d.fragmentFunction isKindOfClass:[NBFunction class]])) {
  if(error)*error=nbError(@"foreign function");return false;
 }
 if(![(NBFunction *)d.vertexFunction handle] || (d.fragmentFunction && ![(NBFunction *)d.fragmentFunction handle])) {
  if(error)*error=nbError(@"a Core Image kernel function is only stitched");return false;
 }
 p->vertex=[(NBFunction *)d.vertexFunction handle];p->fragment=d.fragmentFunction?[(NBFunction *)d.fragmentFunction handle]:nullptr;
 // Each stage's visible functions (MTLRenderPipelineDescriptor vertexLinkedFunctions/fragmentLinkedFunctions): RenderBox's fragment
 // functions call custom_blend through them; without them the runtime refused the pipeline (MissingInput LinkedFunction) and the render
 // server aborted in CA::OGL::MetalContext::create_pipeline_state.
 MTLLinkedFunctions *stages[2]={d.vertexLinkedFunctions,d.fragmentLinkedFunctions};
 for(unsigned stage=0;stage<2;++stage) {
  MTLLinkedFunctions *linked=stages[stage];
  if(linked.binaryFunctions.count || linked.groups.count) {
   if(error)*error=nbError(@"render binary/grouped linked functions are not implemented");return false;
  }
  if(!linkedHandles(linked.functions,p->linked[stage*2]) || !linkedHandles(linked.privateFunctions,p->linked[stage*2+1])) {
   if(error)*error=nbError(@"foreign linked function");return false;
  }
 }
 p->vertex_linked=p->linked[0].data();p->vertex_linked_count=p->linked[0].size();
 p->vertex_private_linked=p->linked[1].data();p->vertex_private_linked_count=p->linked[1].size();
 p->fragment_linked=p->linked[2].data();p->fragment_linked_count=p->linked[2].size();
 p->fragment_private_linked=p->linked[3].data();p->fragment_private_linked_count=p->linked[3].size();
 for(unsigned i=0;i<8;i++) {
  MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];
  p->colors[i]={(uint64_t)a.pixelFormat,(uint64_t)a.writeMask,(uint64_t)a.blendingEnabled,(uint64_t)a.sourceRGBBlendFactor,(uint64_t)a.destinationRGBBlendFactor,
      (uint64_t)a.rgbBlendOperation,(uint64_t)a.sourceAlphaBlendFactor,(uint64_t)a.destinationAlphaBlendFactor,(uint64_t)a.alphaBlendOperation};
 }
 p->depth_format=d.depthAttachmentPixelFormat;p->stencil_format=d.stencilAttachmentPixelFormat;p->samples=d.rasterSampleCount;
 p->topology=d.inputPrimitiveTopology;p->rasterization=d.rasterizationEnabled;
 p->alpha_to_coverage=d.alphaToCoverageEnabled;p->alpha_to_one=d.alphaToOneEnabled;
 p->max_amplification=d.maxVertexAmplificationCount;p->indirect=d.supportIndirectCommandBuffers;
 p->vertex_call_depth=d.maxVertexCallStackDepth;p->fragment_call_depth=d.maxFragmentCallStackDepth;
 p->adding_vertex=d.supportAddingVertexBinaryFunctions;p->adding_fragment=d.supportAddingFragmentBinaryFunctions;
 for(NSUInteger i=0;i<31;i++){p->vertex_mutability[i]=d.vertexBuffers[i].mutability;p->fragment_mutability[i]=d.fragmentBuffers[i].mutability;}
 if(MTLVertexDescriptor *v=d.vertexDescriptor) {
  for(unsigned i=0;i<31;i++) {
   MTLVertexAttributeDescriptor *a=v.attributes[i];if(a.format==MTLVertexFormatInvalid)continue;
   p->vertex_inputs=1;p->attributes[i]={(uint64_t)a.format,a.offset,a.bufferIndex};
   if(a.bufferIndex<31){MTLVertexBufferLayoutDescriptor *l=v.layouts[a.bufferIndex];p->layouts[a.bufferIndex]={l.stride,(uint64_t)l.stepFunction,l.stepRate};}
  }
 }
 return true;
}

#include "NativeMetalReflection.inc"

// ---- heaps ----
// Metal heaps over the runtime's: an automatic heap places each resource, a placement heap takes an offset. Resources made from one keep it
// alive (their `heap`); a heap's resources share its storage mode, CPU cache mode and (here) hazard tracking mode.
@interface NBHeap : NBObject
@property(nonatomic) NmbHeap *handle;
@property(nonatomic) MTLResourceOptions options;
@property(nonatomic) MTLHeapType heapType;
@end
@implementation NBHeap
- (void)dealloc {nmb_heap_release(_handle);}
- (void)purgeHold:(BOOL)hold {if(hold)nmb_heap_hold(_handle);else nmb_heap_unhold(_handle);}
- (NSUInteger)size {return nmb_heap_size(_handle);}
- (NSUInteger)usedSize {return nmb_heap_used_size(_handle);}
- (NSUInteger)currentAllocatedSize {return nmb_heap_allocated_size(_handle);}
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {return nmb_heap_max_available_size(_handle,alignment);}
- (MTLResourceOptions)resourceOptions {return _options;}
- (MTLStorageMode)storageMode {return (MTLStorageMode)((_options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift);}
- (MTLCPUCacheMode)cpuCacheMode {return (MTLCPUCacheMode)((_options&MTLResourceCPUCacheModeMask)>>MTLResourceCPUCacheModeShift);}
- (MTLHazardTrackingMode)hazardTrackingMode {return (MTLHazardTrackingMode)((_options&MTLResourceHazardTrackingModeMask)>>MTLResourceHazardTrackingModeShift);}
- (MTLHeapType)type {return _heapType;}
- (uint64_t)protectionOptions {return 0;}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
 return plj110PurgeAnswer(nmb_heap_set_purgeable_state(_handle,state),state,"heap");
}
- (id<MTLBuffer>)bufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(uint64_t)offset {
 NmbBuffer *handle=nmb_heap_new_buffer(_handle,length,options,offset);
 if(!handle){NBLOG(@"native-metal: heap buffer refused: %@",lastError());return nil;}
 NBBuffer *buffer=[NBBuffer new];buffer.handle=handle;buffer.options=options;buffer.parentHeap=(id<MTLHeap>)self;
 buffer.heapOffset=offset==UINT64_MAX?0:offset;
 registerRootBuffer(handle,PLJ110BufferKindGPUOwned,PLJ110BufferOwnershipDriver,length,0);
 return (id<MTLBuffer>)buffer;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {return [self bufferWithLength:length options:options offset:UINT64_MAX];}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
 return [self bufferWithLength:length options:options offset:offset];
}
- (id<MTLTexture>)textureWithDescriptor:(MTLTextureDescriptor *)d offset:(uint64_t)offset {
 NmbTextureDescriptor descriptor;if(!textureDescriptor(d,&descriptor))return nil;
 NmbTexture *handle=nmb_heap_new_texture(_handle,&descriptor,offset);
 plj110tp_texture("heap",&descriptor,handle,offset==UINT64_MAX?0:offset,0);
 if(!handle){NBLOG(@"native-metal: heap texture refused: %@",lastError());return nil;}
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);texture.descriptor=descriptor;
 texture.parentHeap=(id<MTLHeap>)self;texture.heapOffset=offset==UINT64_MAX?0:offset;
 registerBufferView(handle,0,PLJ110BufferKindGPUOwned,PLJ110BufferOwnershipDriver,bufferUsageFromMetal(d.usage),
  PLJ110BufferFormatMetal,(uint32_t)descriptor.format,descriptor.width,descriptor.height,0,0,0,0);
 return (id<MTLTexture>)texture;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {return [self textureWithDescriptor:d offset:UINT64_MAX];}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset {return [self textureWithDescriptor:d offset:offset];}
@end
// Apple's SPI resource groups name resources for cache hints (encodeCacheHintTag:/Finalize:); a group only keeps its resources alive.
@interface NBResourceGroup : NBObject
@property(nonatomic,strong) NSArray *resources;
@end
@implementation NBResourceGroup
@end

// Creation and archive population must use the same complete supported descriptor.
static bool computeDescriptor(MTLComputePipelineDescriptor *d,NmbComputePipelineDescriptor *p,std::vector<NmbFunction *> &linkedStore,
                              std::vector<NmbFunction *> &privateStore,NSError **error) {
 if(!d || ![(id)d.computeFunction isKindOfClass:[NBFunction class]] || ![(NBFunction *)d.computeFunction handle]){if(error)*error=nbError(@"foreign compute function");return false;}
 // Metal may materialize empty stage/linked descriptors on access. Preserve the
 // default meaning while refusing state this frontend cannot yet represent.
 MTLStageInputOutputDescriptor *stage=d.stageInputDescriptor;
 bool empty=!stage || (stage.indexType==MTLIndexTypeUInt16 && stage.indexBufferIndex==0);
 for(NSUInteger index=0;stage && index<31;++index) {
  MTLAttributeDescriptor *a=stage.attributes[index];MTLBufferLayoutDescriptor *b=stage.layouts[index];
  empty=empty && a.format==MTLAttributeFormatInvalid && !a.offset && !a.bufferIndex && !b.stride &&
        b.stepFunction==MTLStepFunctionPerVertex && b.stepRate==1;
 }
 if(!empty){if(error)*error=nbError(@"compute stage inputs are not implemented");return false;}
 MTLLinkedFunctions *linked=d.linkedFunctions;
 if(linked.binaryFunctions.count || linked.groups.count || d.preloadedLibraries.count || d.insertLibraries.count) {
  if(error)*error=nbError(@"compute binary/grouped linked functions and dynamic libraries are not implemented");return false;
 }
 if(!linkedHandles(linked.functions,linkedStore) || !linkedHandles(linked.privateFunctions,privateStore)) {
  if(error)*error=nbError(@"foreign linked function");return false;
 }
 p->linked=linkedStore.data();p->linked_count=linkedStore.size();
 p->private_linked=privateStore.data();p->private_linked_count=privateStore.size();
 p->function=[(NBFunction *)d.computeFunction handle];p->max_threads=d.maxTotalThreadsPerThreadgroup;
 p->multiple_of_execution_width=d.threadGroupSizeIsMultipleOfThreadExecutionWidth;p->indirect=d.supportIndirectCommandBuffers;
 p->max_call_stack_depth=d.maxCallStackDepth;p->adding_binary_functions=d.supportAddingBinaryFunctions;
 for(NSUInteger index=0;index<31;++index)p->mutability[index]=d.buffers[index].mutability;
 return true;
}

// ---- binary archives ----
@interface NBBinaryArchive : NBObject
@property(nonatomic) NmbBinaryArchive *handle;
@end
@implementation NBBinaryArchive
- (void)dealloc {nmb_binary_archive_release(_handle);}
- (NSUInteger)options {return 0;}
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
 auto *p=new NBRenderDescriptor();
 const bool ok=renderDescriptor(d,p,error) && nmb_binary_archive_add_render(_handle,p);delete p;
 if(!ok)return failWith<BOOL>(error,@"archive render pipeline",NO);
 if(error)*error=nil;return YES;
}
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)error {
 NmbComputePipelineDescriptor p={};std::vector<NmbFunction *> linked,privateLinked;
 if(!computeDescriptor(d,&p,linked,privateLinked,error))return NO;
 if(!nmb_binary_archive_add_compute_descriptor(_handle,&p))return failWith<BOOL>(error,@"archive compute pipeline",NO);
 if(error)*error=nil;return YES;
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
 if(!url.isFileURL){if(error)*error=nbError(@"a file URL is required");return NO;}
 if(!nmb_binary_archive_serialize(_handle,url.fileSystemRepresentation))return failWith<BOOL>(error,@"archive serialize",NO);
 if(error)*error=nil;return YES;
}
@end

static bool pipelineArchives(NSArray *list,std::vector<NmbBinaryArchive *> &archives,NSError **error) {
 for(id archive in list) {
  if(![archive isKindOfClass:[NBBinaryArchive class]]){if(error)*error=nbError(@"foreign binary archive");return false;}
  archives.push_back([(NBBinaryArchive *)archive handle]);
 }
 return true;
}

@protocol NBOriginalStitching
- (NSString *)newDagStringWithGraphs:(NSArray<MTLFunctionStitchingGraph *> *)graphs;
@end
@interface NBDeviceMethods : NSObject
@end
@implementation NBDeviceMethods
- (NSString *)name {return gName;}
- (NSUInteger)gpuCoreCount {return gShaderCoreCount.load();}
- (uint64_t)dedicatedMemorySize {return 0;}
- (uint64_t)sharedMemorySize {return [NSProcessInfo processInfo].physicalMemory;}
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format {
 return [(id<MTLDevice>)self minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format];
}
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes {
 return [(id<MTLDevice>)self minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA16Float];
}
- (uint64_t)registryID {return gRegistryID;}
- (NSUInteger)maxBufferLength {return nmb_device_max_buffer_length(gDevice);}
- (BOOL)hasUnifiedMemory {return YES;}
- (BOOL)isLowPower {return NO;}
- (BOOL)isRemovable {return NO;}
- (BOOL)isHeadless {return NO;}
// UniXNU's explicit OS admission policy; feature rows and encoders remain strict.
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set {
 static const uint8_t families[]={1,2,1,2,3,1,2,3,1,2,3,4,1,2,3,4,5};
 if((NSUInteger)set>=sizeof families)return NO;
 return [(id<MTLDevice>)self supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1+families[set]-1)];
}
// The original discovery (_MTLAddDevice) runs these four on every device it registers. The target's own versions fill the base class's limits
// and feature tables from a hardware profile (`featureProfile`, `indirectArgumentBufferCapabilities`, a table of Apple GPUs) that this device
// has not got: running them would claim an Apple GPU's capabilities. They are empty here, so a limit or feature the runtime measured is answered
// by this file's own answers (installAnswers) and any other stays the base class's neutral 0/NO. Nothing is claimed that nothing measured.
// One exception, initLimits: the base class's limits is an inline struct in the device object and not every
// consumer asks the device a selector. PhotosUICore takes its texture-redraw size straight from the struct
// (maxTextureWidth2D/Height2D at limits+0x84/0x88), so a struct left at zero makes it create a 0x0 context
// and trip its own assertion (MobileSlideShow aborts in PXGCreateContext, PXGTextureUtilities.m:290). So
// initLimits writes the texture dimensions the Vulkan device measured into the struct — only those fields,
// only measured values. The field offsets are the 20H392 Metal binary's own (from its accessors: +0x80 1D
// width, +0x84/+0x88 2D width/height, +0x8c/+0x90/+0x94 3D width/height/depth, +0x98 cube, +0x9c layers);
// the struct's offset in the object comes from the runtime. The profile's other fields stay neutral 0.
- (void)initLimits {
 uint32_t dims[8]={};
 if(!nmb_device_texture_limits(gDevice,dims)){NBLOG(@"native-metal: initLimits: no texture limits: %@",lastError());return;}
 Ivar ivar=class_getInstanceVariable(object_getClass(self),"_limits");
 if(!ivar){NBLOG(@"native-metal: initLimits: base class has no _limits ivar; limits struct left zero");return;}
 static const uint8_t fieldOffsets[8]={0x80,0x84,0x88,0x8c,0x90,0x94,0x98,0x9c};
 uint32_t *fields=(uint32_t *)((char *)(__bridge void *)self+ivar_getOffset(ivar));
 for(int i=0;i<8;i++)fields[fieldOffsets[i]/4]=dims[i];
 NBLOG(@"native-metal: initLimits: texture limits 2D %ux%u, 1D %u, 3D %u, cube %u, layers %u",dims[1],dims[2],dims[0],dims[3],dims[6],dims[7]);
}
- (void)initFeatureQueries {}
- (void)initGPUFamilySupport {}
- (void)initWorkarounds {}
- (NSString *)productName {return gName;}
- (NSString *)vendorName {char name[64]={};nmb_device_vendor_name(gDevice,name,sizeof name);return [NSString stringWithUTF8String:name];}
- (MTLSize)maxThreadsPerThreadgroup {
 uint64_t s[3]={};if(!nmb_device_max_threads_per_threadgroup(gDevice,s))NBLOG(@"native-metal: maxThreadsPerThreadgroup: %@",lastError());
 return MTLSizeMake(s[0],s[1],s[2]);
}
- (void)doesNotRecognizeSelector:(SEL)selector {
 if(gMissing)gMissing("PLJ110GeneralMetalDevice",sel_getName(selector));
 noteProblem([NSString stringWithFormat:@"missing device %s",sel_getName(selector)]);
 [super doesNotRecognizeSelector:selector];
}
- (id<MTLEvent>)newEvent {
 NmbEvent *handle=nmb_event_new(gDevice,false);if(!handle)return nil;
 NBEvent *event=[NBEvent new];event.handle=handle;return (id<MTLEvent>)event;
}
- (id<MTLSharedEvent>)newSharedEvent {
 NmbEvent *handle=nmb_event_new(gDevice,true);if(!handle)return nil;
 NBSharedEvent *event=[NBSharedEvent new];event.handle=handle;return (id<MTLSharedEvent>)event;
}
- (id<MTLFence>)newFence {
 NmbFence *handle=nmb_fence_new(gDevice);if(!handle)return nil;
 NBFence *fence=[NBFence new];fence.handle=handle;return (id<MTLFence>)fence;
}
- (id<MTLCommandQueue>)newCommandQueue {
 NmbQueue *handle=nmb_queue_new(gDevice);if(!handle)return nil;
 NBQueue *queue=[NBQueue new];queue.handle=handle;return (id<MTLCommandQueue>)queue;
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)d {
 if(!d)return nil;
 NmbHeap *handle=nmb_heap_new(gDevice,d.type,d.size,(uint64_t)d.resourceOptions);
 if(!handle){NBLOG(@"native-metal: heap refused: %@",lastError());return nil;}
 NBHeap *heap=[NBHeap new];heap.handle=handle;heap.options=d.resourceOptions;heap.heapType=d.type;return (id<MTLHeap>)heap;
}
- (id)newResourceGroupFromResources:(const id __unsafe_unretained [])resources count:(NSUInteger)count {
 NBResourceGroup *group=[NBResourceGroup new];
 NSMutableArray *held=[NSMutableArray arrayWithCapacity:count];
 for(NSUInteger i=0;i<count;i++)if(resources[i])[held addObject:resources[i]];
 group.resources=held;return group;
}
// Not made here: a texture over raw memory in Apple's layout, and Apple's texture layout object. Both are refused, with the reason, rather than
// answered with a guessed shape.
- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)d deallocator:(void (^)(void *,NSUInteger))deallocator {
 (void)bytes;(void)length;(void)d;(void)deallocator;
 NBLOG(@"native-metal: newTextureWithBytesNoCopy:length:descriptor:deallocator: is not implemented (Apple's texture layout of raw memory is not known)");
 return nil;
}
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)d isHeapOrBufferBacked:(BOOL)backed {
 (void)d;(void)backed;
 NBLOG(@"native-metal: newTextureLayoutWithDescriptor:isHeapOrBufferBacked: is not implemented (Apple's layout object is not known)");
 return nil;
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {(void)count;return [(id<MTLDevice>)self newCommandQueue];}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
 NmbBuffer *handle=nmb_buffer_new(gDevice,length,options,nullptr);
 if(!handle){NBLOG(@"native-metal: buffer refused: %@",lastError());return nil;}
 NBBuffer *buffer=[NBBuffer new];buffer.handle=handle;buffer.options=options;
 registerRootBuffer(handle,PLJ110BufferKindGPUOwned,PLJ110BufferOwnershipDriver,length,0);
 return (id<MTLBuffer>)buffer;
}
- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options {
 if(!bytes)return nil;
 NmbBuffer *handle=nmb_buffer_new(gDevice,length,options,bytes);
 if(!handle){NBLOG(@"native-metal: buffer refused: %@",lastError());return nil;}
 NBBuffer *buffer=[NBBuffer new];buffer.handle=handle;buffer.options=options;
 registerRootBuffer(handle,PLJ110BufferKindGPUOwned,PLJ110BufferOwnershipDriver,length,0);
 return (id<MTLBuffer>)buffer;
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options deallocator:(void (^)(void *,NSUInteger))deallocator {
 void *context=deallocator?(__bridge_retained void *)[deallocator copy]:nullptr;
 NmbBuffer *handle=nmb_buffer_new_no_copy_releasing(gDevice,pointer,length,options,context?plj110_release_no_copy_block:nullptr,context);
 if(!handle){if(context)(void)(__bridge_transfer id)context;NBLOG(@"native-metal: no-copy buffer refused: %@",lastError());return nil;}
 NBBuffer *buffer=[NBBuffer new];buffer.handle=handle;buffer.options=options;
 buffer.wrapped=pointer;
 registerRootBuffer(handle,PLJ110BufferKindHostLinear,PLJ110BufferOwnershipImported,length,0);
 {  // rev252cb: no-copy host memory joins the cache scope like IOSurfaces (page-rounded, as the kernel imports it)
  const uint64_t page=(uint64_t)getpagesize(),p0=(uint64_t)(uintptr_t)pointer;
  const uint64_t base=p0&~(page-1),bytes=((p0+length+page-1)&~(page-1))-base;
  if(length&&scopeCall(NBScopeRegister,base,bytes)){buffer.scopeBase=base;buffer.scopeBytes=bytes;buffer.scopeNoCopy=YES;}
 }
 return (id<MTLBuffer>)buffer;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {
 NmbTextureDescriptor descriptor;if(!textureDescriptor(d,&descriptor))return nil;
 NmbTexture *handle=nmb_texture_new(gDevice,&descriptor);noteFormat((uint32_t)descriptor.format,handle!=nullptr);
 plj110tp_texture("device",&descriptor,handle,0,0);
 if(!handle){NBLOG(@"native-metal: texture refused: %@",lastError());return nil;}
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);texture.descriptor=descriptor;
 registerBufferView(handle,0,PLJ110BufferKindGPUOwned,PLJ110BufferOwnershipDriver,bufferUsageFromMetal(d.usage),
  PLJ110BufferFormatMetal,(uint32_t)descriptor.format,descriptor.width,descriptor.height,0,0,0,0);
 return (id<MTLTexture>)texture;
}
// The native host-import path pins this process's surface mapping and maps its
// pages into the PLJ110 GPU context. Runtime memory/coherency requirements must be
// satisfied before this call can create a usable texture.
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane {
 const size_t planes=surface?IOSurfaceGetPlaneCount(surface):0;
 if(!surface||!d||(planes?plane>=planes:plane!=0))return nil;
 void *base=IOSurfaceGetBaseAddress(surface);const size_t page=(size_t)getpagesize(),allocation=IOSurfaceGetAllocSize(surface);
 if(!page||(page&(page-1))||!base||((uintptr_t)base&(page-1))||!allocation||allocation>SIZE_MAX-(page-1))return nil;
 const uintptr_t start=planes?(uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface,plane):(uintptr_t)base;
 const size_t row=planes?IOSurfaceGetBytesPerRowOfPlane(surface,plane):IOSurfaceGetBytesPerRow(surface);
 if(start<(uintptr_t)base||start-(uintptr_t)base>=allocation||!row)return nil;
 const size_t bytes=(allocation+page-1)&~(page-1);
 NBBuffer *buffer=surfaceBuffer(surface,base,bytes);if(!buffer)return nil;
 NBTexture *texture=nil;
 if(planes<2)texture=textureOnBuffer(buffer,d,start-(uintptr_t)base,row,true);
 else {
  if(planes!=2)return nil;
  uintptr_t chroma=(uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface,1);
  size_t chromaRow=IOSurfaceGetBytesPerRowOfPlane(surface,1);
  if(chroma<(uintptr_t)base||chroma-(uintptr_t)base>=allocation||!chromaRow)return nil;
  NmbTextureDescriptor desc;if(!textureDescriptor(d,&desc))return nil;
  NmbTexture *handle=nmb_texture_new_on_surface(buffer.handle,&desc,start-(uintptr_t)base,row,IOSurfaceGetPixelFormat(surface),plane,
   IOSurfaceGetWidth(surface),IOSurfaceGetHeight(surface),chroma-(uintptr_t)base,chromaRow);
  if(!handle){NBLOG(@"native-metal: planar surface texture refused: %@",lastError());return nil;}
  texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&desc);texture.descriptor=desc;texture.buffer=buffer;texture.offset=start-(uintptr_t)base;texture.rowBytes=row;
  struct PLJ110BufferDesc planar;memset(&planar,0,sizeof(planar));
  planar.abi=PLJ110_BUFFER_ABI;planar.kind=PLJ110BufferKindIOSurface;planar.ownership=PLJ110BufferOwnershipImported;
  planar.usage=bufferUsageFromMetal(d.usage);planar.format_domain=PLJ110BufferFormatIOSurface;
  planar.format=(uint32_t)IOSurfaceGetPixelFormat(surface);
  planar.width=IOSurfaceGetWidth(surface);planar.height=IOSurfaceGetHeight(surface);
  planar.surface_id=IOSurfaceGetID(surface);planar.parent=bufferKey(buffer.handle);
  planar.plane_count=2;
  planar.planes[0].offset=start-(uintptr_t)base;planar.planes[0].stride=row;
  planar.planes[1].offset=chroma-(uintptr_t)base;planar.planes[1].stride=chromaRow;
  plj110_buffer_register(bufferKey(handle),&planar);
 }
 if(!texture)return nil;texture.surface=(IOSurfaceRef)CFRetain(surface);texture.surfacePlane=plane;
 // Observe the actual surface-to-runtime layout, not width*4 guesses. This
 // samples successful imports only; neither changes row pitch nor suppresses
 // a clear or a failed render. No pixel data is copied for diagnostics.
 static std::atomic<uint64_t> imports{0};const uint64_t count=++imports;
 if(count<=8||count%128==0) {
  NBLOG(@"PLJ110 SURFACE layout: imports=%llu id=%u plane=%llu/%llu surface=%llux%llu texture=%llux%llu format=%llu fourcc=%08x row=%llu offset=%llu allocation=%llu import=%llu",
   (unsigned long long)count,IOSurfaceGetID(surface),(unsigned long long)plane,(unsigned long long)planes,
   (unsigned long long)IOSurfaceGetWidth(surface),(unsigned long long)IOSurfaceGetHeight(surface),
   (unsigned long long)d.width,(unsigned long long)d.height,(unsigned long long)d.pixelFormat,IOSurfaceGetPixelFormat(surface),
   (unsigned long long)row,(unsigned long long)(start-(uintptr_t)base),(unsigned long long)allocation,(unsigned long long)bytes);
  uint64_t routes[6]={};
  if(nmb_device_texture_import_stats(gDevice,routes))
   NBLOG(@"PLJ110 TEXTURE routes: direct=%llu pitched=%llu shadow=%llu reject_pitch=%llu reject_image=%llu reject_memory=%llu",
    (unsigned long long)routes[0],(unsigned long long)routes[1],(unsigned long long)routes[2],
    (unsigned long long)routes[3],(unsigned long long)routes[4],(unsigned long long)routes[5]);
 }
 return (id<MTLTexture>)texture;
}
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
 if(!data){if(error)*error=nbError(@"no library data");return nil;}
 const void *bytes=nullptr;size_t size=0;dispatch_data_t mapped=dispatch_data_create_map(data,&bytes,&size);
 const uint64_t libraryBegan=nowUs();
 NmbLibrary *handle=nmb_library_new(gDevice,bytes,size,false);gTimeLibrary.add(libraryBegan);
 if(!handle)return failWith<id<MTLLibrary>>(error,@"library",nil);
 NBLibrary *library=[NBLibrary new];library.handle=handle;library.storage=mapped;library.bytes=(const uint8_t *)bytes;library.length=size;library.origin=@"dispatch-data";
 if(error)*error=nil;return (id<MTLLibrary>)library;
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)error {
 NSData *bytes=path?[NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:error]:nil;if(!bytes)return nil;
 const uint64_t libraryBegan=nowUs();
 NmbLibrary *handle=nmb_library_new(gDevice,bytes.bytes,bytes.length,false);gTimeLibrary.add(libraryBegan);
 if(!handle)return failWith<id<MTLLibrary>>(error,@"library",nil);
 NBLibrary *library=[NBLibrary new];library.handle=handle;library.storage=bytes;library.bytes=(const uint8_t *)bytes.bytes;library.length=bytes.length;library.origin=path;
 if(error)*error=nil;return (id<MTLLibrary>)library;
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
 if(!url.isFileURL){if(error)*error=nbError(@"a file URL is required");return nil;}
 return [(id<MTLDevice>)self newLibraryWithFile:url.path error:error];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
 NSURL *url=[bundle URLForResource:@"default" withExtension:@"metallib"];
 if(!url){if(error)*error=nbError(@"the bundle has no default.metallib");return nil;}
 return [(id<MTLDevice>)self newLibraryWithURL:url error:error];
}
- (id<MTLLibrary>)newDefaultLibrary {return [(id<MTLDevice>)self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:nil];}
#include "NativeMetalLibraryMethods.inc"

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError **)error {
 return [(id<MTLDevice>)self newComputePipelineStateWithFunction:function options:MTLPipelineOptionNone reflection:nil error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options
                                                         reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error {
 if(reflection)*reflection=nil;
 if(![(id)function isKindOfClass:[NBFunction class]] || ![(NBFunction *)function handle]){if(error)*error=nbError(@"foreign or stitch-only compute function");return nil;}
 const NmbPipelineOptions creation={(uint64_t)options,nullptr,0};
 const uint64_t pipelineBegan=nowUs();
 NmbComputePipeline *handle=nmb_compute_pipeline_new_with_options(gDevice,[(NBFunction *)function handle],&creation);gTimePipeline.add(pipelineBegan);
 if(!handle)return failWith<id<MTLComputePipelineState>>(error,@"compute pipeline",nil);
 if(reflection && wantsReflection(options)) {
  NmbComputePipelineDescriptor p={};p.function=[(NBFunction *)function handle];p.max_call_stack_depth=1;
  *reflection=(MTLComputePipelineReflection *)computeReflection(&p);
  if(!*reflection){nmb_compute_pipeline_release(handle);return failWith<id<MTLComputePipelineState>>(error,@"compute reflection",nil);}
 }
 NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;gPipelines++;if(error)*error=nil;return (id<MTLComputePipelineState>)state;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)options
                                                       reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error {
 if(reflection)*reflection=nil;
 NmbComputePipelineDescriptor p={};std::vector<NmbFunction *> linked,privateLinked;
 if(!computeDescriptor(d,&p,linked,privateLinked,error))return nil;
 std::vector<NmbBinaryArchive *> archives;
 if(!pipelineArchives(d.binaryArchives,archives,error))return nil;
 const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
 const uint64_t pipelineBegan=nowUs();
 NmbComputePipeline *handle=nmb_compute_pipeline_new_with_descriptor(gDevice,&p,&creation);gTimePipeline.add(pipelineBegan);
 if(!handle)return failWith<id<MTLComputePipelineState>>(error,@"compute pipeline",nil);
 if(reflection && wantsReflection(options)) {
  *reflection=(MTLComputePipelineReflection *)computeReflection(&p);
  if(!*reflection){nmb_compute_pipeline_release(handle);return failWith<id<MTLComputePipelineState>>(error,@"compute reflection",nil);}
 }
 NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;state.label=d.label;gPipelines++;
 if(error)*error=nil;return (id<MTLComputePipelineState>)state;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)error {
 return [(id<MTLDevice>)self newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:error];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
 NSError *error=nil;MTLComputePipelineReflection *reflection=nil;
 id<MTLComputePipelineState> state=[(id<MTLDevice>)self newComputePipelineStateWithDescriptor:d options:options reflection:&reflection error:&error];
 if(handler)handler(state,reflection,error);
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
 return [(id<MTLDevice>)self newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {
 if(reflection)*reflection=nil;
 auto *p=new NBRenderDescriptor();
 if(!renderDescriptor(d,p,error)){delete p;return nil;}
 std::vector<NmbBinaryArchive *> archives;
 if(!pipelineArchives(d.binaryArchives,archives,error)){delete p;return nil;}
 const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
 const uint64_t pipelineBegan=nowUs();
 NmbRenderPipeline *handle=nmb_render_pipeline_new_with_options(gDevice,p,&creation);gTimePipeline.add(pipelineBegan);
 if(handle && reflection && wantsReflection(options)) {
  *reflection=(MTLRenderPipelineReflection *)renderReflection(p);
  if(!*reflection){nmb_render_pipeline_release(handle);delete p;return failWith<id<MTLRenderPipelineState>>(error,@"render reflection",nil);}
 }
 delete p;
 if(!handle)return failWith<id<MTLRenderPipelineState>>(error,@"render pipeline",nil);
 NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;
 state.padLayout=[d.vertexDescriptor copy];
 state.padRasterization=d.rasterizationEnabled&&nmb_render_pipeline_vertex_readonly(handle);
 if(captureOptions().inputs||captureOptions().tracksGeometry()) {
 state.traceVertex=d.vertexFunction.name;state.traceFragment=d.fragmentFunction.name;
 state.traceVertexID=plj110FrameObjectID(d.vertexFunction);state.traceFragmentID=plj110FrameObjectID(d.fragmentFunction);
 if(captureOptions().tracksGeometry() || [d.vertexFunction.name containsString:@"blur"] || [d.fragmentFunction.name containsString:@"blur"])state.traceLayout=[d.vertexDescriptor copy];
  NSMutableString *blend=[NSMutableString string];
  NSMutableArray *masks=[NSMutableArray array];
  for(unsigned i=0;i<8;i++) {
  MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];
  [masks addObject:@(a.pixelFormat!=MTLPixelFormatInvalid?a.writeMask:0)];
  if(a.pixelFormat==MTLPixelFormatInvalid)continue;
  [blend appendFormat:@" c%u=fmt%llu/mask%llu/en%u/rgb%llu,%llu,%llu/a%llu,%llu,%llu",i,(unsigned long long)a.pixelFormat,(unsigned long long)a.writeMask,a.blendingEnabled,(unsigned long long)a.sourceRGBBlendFactor,(unsigned long long)a.destinationRGBBlendFactor,(unsigned long long)a.rgbBlendOperation,(unsigned long long)a.sourceAlphaBlendFactor,(unsigned long long)a.destinationAlphaBlendFactor,(unsigned long long)a.alphaBlendOperation];
 }
 state.traceBlend=blend;state.traceWriteMasks=masks;
 }
 gPipelines++;if(error)*error=nil;return (id<MTLRenderPipelineState>)state;
}
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)d error:(NSError **)error {
 if(d.url && !d.url.isFileURL){if(error)*error=nbError(@"a file URL is required");return nil;}
 NmbBinaryArchive *handle=nmb_binary_archive_new(gDevice,d.url?d.url.fileSystemRepresentation:nullptr);
 if(!handle)return failWith<id<MTLBinaryArchive>>(error,@"binary archive",nil);
 NBBinaryArchive *archive=[NBBinaryArchive new];archive.handle=handle;if(error)*error=nil;return (id<MTLBinaryArchive>)archive;
}
- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor *)d {
 const uint64_t row=nmb_device_linear_bytes_per_row(gDevice,d.pixelFormat,d.width);
 if(!row)NBLOG(@"native-metal: requiredLinearTextureBytesPerRow: %@",lastError());
 return row;
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)d {
 NmbSamplerDescriptor s={(uint64_t)d.minFilter,(uint64_t)d.magFilter,(uint64_t)d.mipFilter,(uint64_t)d.sAddressMode,(uint64_t)d.tAddressMode,(uint64_t)d.rAddressMode,
     (uint64_t)d.borderColor,(uint64_t)d.normalizedCoordinates,d.maxAnisotropy,(uint64_t)d.compareFunction,(uint64_t)d.lodAverage,d.lodMinClamp,d.lodMaxClamp,(uint64_t)d.supportArgumentBuffers};
 NmbSampler *handle=nmb_sampler_new(gDevice,&s);
 plj110tp_sampler(s.min_filter,s.mag_filter,s.mip_filter,s.s_address,s.t_address,s.normalized,handle!=nullptr);
 if(!handle){NBLOG(@"native-metal: sampler refused: %@",lastError());return nil;}
 NBSampler *sampler=[NBSampler new];sampler.handle=handle;
 if(captureOptions().inputs)sampler.traceState=[NSString stringWithFormat:@"min%llu/mag%llu/mip%llu/address%llu,%llu,%llu/norm%llu/lod%g,%g",s.min_filter,s.mag_filter,s.mip_filter,s.s_address,s.t_address,s.r_address,s.normalized,s.lod_min,s.lod_max];
 return (id<MTLSamplerState>)sampler;
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)d {
 auto face=[](MTLStencilDescriptor *s)->NmbStencil {
  return {(uint64_t)s.stencilCompareFunction,(uint64_t)s.stencilFailureOperation,(uint64_t)s.depthFailureOperation,(uint64_t)s.depthStencilPassOperation,s.readMask,s.writeMask};
 };
 NmbDepthStencilDescriptor s={(uint64_t)d.depthCompareFunction,(uint64_t)d.depthWriteEnabled,face(d.frontFaceStencil),face(d.backFaceStencil)};
 NmbDepthStencil *handle=nmb_depth_stencil_new(gDevice,&s);
 if(!handle){NBLOG(@"native-metal: depth/stencil state refused: %@",lastError());return nil;}
 NBDepthStencil *state=[NBDepthStencil new];state.handle=handle;return (id<MTLDepthStencilState>)state;
}
@end

// The device queries the runtime answers (nmb_device_answer_selector), as methods of the device class. One without an argument is read once
// and installed only where the device has an answer of its own; one with an argument asks the runtime each call, and a refusal answers 0/NO
// with the reason logged.
// iOS16 Metal's library builder probes this optional private selector before
// dereferencing TargetDeviceInfo+0x10. _MTLDevice inherits an implementation
// that returns NULL; this backend does not supply Apple's target descriptor.
// Report its absence so the original builder takes its explicit fallback.
static BOOL deviceRespondsToSelector(id object,SEL method,SEL query) {
 if(query==sel_registerName("targetDeviceInfo")) {
  static std::atomic<bool> logged{false};
  if(!logged.exchange(true))NBLOG(@"native-metal: targetDeviceInfo unavailable; using framework fallback");
  return NO;
 }
 struct objc_super parent={object,class_getSuperclass(object_getClass(object))};
 return ((BOOL (*)(struct objc_super *,SEL,SEL))objc_msgSendSuper)(&parent,method,query);
}
static std::unordered_map<SEL,uint64_t> gAnswers;
static NSUInteger countAnswer(id,SEL cmd) {return (NSUInteger)gAnswers.at(cmd);}
static BOOL flagAnswer(id,SEL cmd) {return gAnswers.at(cmd)!=0;}
static uint64_t askAnswer(SEL cmd,NSUInteger arg) {
 uint64_t value=0;
 if(!nmb_device_answer(gDevice,sel_getName(cmd),arg,&value)){NBLOG(@"native-metal: %s(%lu): %@",sel_getName(cmd),(unsigned long)arg,lastError());return 0;}
 return value;
}
static NSUInteger countArgAnswer(id,SEL cmd,NSUInteger arg) {return (NSUInteger)askAnswer(cmd,arg);}
static BOOL flagArgAnswer(id,SEL cmd,NSUInteger arg) {return askAnswer(cmd,arg)!=0;}
static void installAnswers(Class cls) {
 uint32_t kind=0;
 for(size_t i=0;const char *name=nmb_device_answer_selector(i,&kind);i++) {
  SEL sel=sel_registerName(name);uint64_t value=0;
  switch(kind) {
  case NMB_ANSWER_COUNT: case NMB_ANSWER_FLAG:
   if(!nmb_device_answer(gDevice,name,0,&value)){NBLOG(@"native-metal: no device answer: %@",lastError());continue;}
   // Extended-range 10-bit (XR10) framebuffers are withheld: this display chain presents 8-bit BGRX scanout only. The render server picks its
   // wide-gamut 64-bit (and Apple-compressed) framebuffer when a device offers them, and the display driver could not show it (int-089: the
   // swap's surface was '&w4a', 8 bytes per pixel, and every swap was refused).
   if(!strcmp(name,"supportsExtendedXR10Formats"))value=0;
   gAnswers[sel]=value;
   class_addMethod(cls,sel,kind==NMB_ANSWER_COUNT?(IMP)countAnswer:(IMP)flagAnswer,kind==NMB_ANSWER_COUNT?"Q16@0:8":"B16@0:8");
   break;
  case NMB_ANSWER_COUNT_ARG: class_addMethod(cls,sel,(IMP)countArgAnswer,"Q24@0:8Q16");break;
  case NMB_ANSWER_FLAG_ARG: class_addMethod(cls,sel,(IMP)flagArgAnswer,"B24@0:8Q16");break;
  }
 }
}

#include "NativeMetalAPISupplement.inc"
#if PLJ110_RUNTIME_LATEST
#include "NativeMetalIO.inc"
#include "NativeMetalCounters.inc"
#endif

extern "C" id native_bridge_metal_open(const char *loader,const char *cache,uint64_t registryID,void (*missing)(const char *,const char *)) {
 if(gDeviceObject)return gDeviceObject;
 gMissing=missing;gInFlight=[NSMutableSet set];
 // Host-page textures (boot-arg token plj110h1 opts back in to InPlaceWrites):
 // rendering directly into imported IOSurface pages (353ae1c) caused the swipe
 // mosaic (rev244: gone with metal2vulkan's default InPlace policy, where
 // render targets and shader writes use a shadow). Default is that safe policy
 // until the imported-memory cache handoff for in-place render targets is fixed.
 {
  char args[4096]={};size_t bytes=sizeof(args)-1;bool writes=false;
  if(!sysctlbyname("kern.bootargs",args,&bytes,nullptr,0)) {
   args[sizeof(args)-1]=0;
   for(const char *p=args;*p;){while(*p&&(unsigned char)*p<=32)++p;const char *e=p;while(*e&&(unsigned char)*e>32)++e;if(e-p==4&&!memcmp(p,"plj110h1",4))writes=true;p=e;}
  }
  if(writes)setenv("PLJ110_HOST_TEXTURE_INPLACE_WRITES","1",1);
  NBLOG(@"PLJ110 HOST TEXTURES: policy=%s (plj110h1 = InPlaceWrites, mosaic risk)",writes?"InPlaceWrites":"InPlace");
 }
 // Asynchronous submission, step 1 (boot-arg token plj110q1): Mesa's threaded
 // vk_queue submit mode. vkQueueSubmit enqueues and returns; the synchronous
 // native submit and the fence signal run on Mesa's submit thread, so Metal
 // encoding overlaps GPU execution (rev244: ~2.3 synchronous 14-17 ms jobs per
 // frame, ~9 frames/s). Kernel queue and exact resource sets come next.
 {
  char args[4096]={};size_t bytes=sizeof(args)-1;bool threaded=false;
  if(!sysctlbyname("kern.bootargs",args,&bytes,nullptr,0)) {
   args[sizeof(args)-1]=0;
   for(const char *p=args;*p;){while(*p&&(unsigned char)*p<=32)++p;const char *e=p;while(*e&&(unsigned char)*e>32)++e;if(e-p==4&&(!memcmp(p,"plj110q1",4)||!memcmp(p,"plj110qd",4)))threaded=true;p=e;}
  }
  if(threaded)setenv("MESA_VK_ENABLE_SUBMIT_THREAD","1",1);
  NBLOG(@"PLJ110 SUBMIT: vk_queue mode=%s (plj110q1/plj110qd = Mesa submit thread; plj110qd also lock-free display)",threaded?"threaded":"immediate");
 }
 // Purgeable discard (plugin 280, NativeMetalPurge.rs): boot-arg token plj110v0 keeps every resource fixed (state kept, nothing
 // discarded), for an A/B on the same image. Read by the bridge as the device opens.
 {
  char args[4096]={};size_t bytes=sizeof(args)-1;bool off=false;
  if(!sysctlbyname("kern.bootargs",args,&bytes,nullptr,0)) {
   args[sizeof(args)-1]=0;
   for(const char *p=args;*p;){while(*p&&(unsigned char)*p<=32)++p;const char *e=p;while(*e&&(unsigned char)*e>32)++e;if(e-p==4&&!memcmp(p,"plj110v0",4))off=true;p=e;}
  }
  if(off)setenv("NATIVE_METAL_PURGE","0",1);else unsetenv("NATIVE_METAL_PURGE");
  NBLOG(@"PLJ110 PURGE: %s (plj110v0 = off) age=%llums",off?"off":"on",(unsigned long long)nmb_purge_age_ms());
 }
 gDevice=nmb_device_open(loader,cache);
 if(!gDevice){NBLOG(@"native-metal: device refused: %s",nmb_last_error());return nil;}
 char name[128]={};nmb_device_name(gDevice,name,sizeof name);gName=[NSString stringWithUTF8String:name];gRegistryID=registryID;
 // Keep all waived rows visible. Admission never rewrites a hardware feature.
 const int64_t admitted[]={1001,1002,1003,3001,3002};
 for(int64_t family:admitted) {
  char reasons[16384]={};size_t bytes=nmb_device_family_blockers(gDevice,family,reasons,sizeof reasons);
  for(NSString *line in [[NSString stringWithUTF8String:reasons] componentsSeparatedByString:@"\n"])
   if(line.length)NSLog(@"native-metal: family admission %@",line);
  if(bytes>=sizeof reasons)NSLog(@"native-metal: family admission truncated bytes=%lu",(unsigned long)bytes);
 }
 NSLog(@"native-metal: UniXNU admission policy; Mali shader cores=%u; individual API refusals retained",gShaderCoreCount.load());

 Class base=objc_getClass("_MTLDevice");
#if !TARGET_OS_IPHONE
 // Host instrument: on NSObject every selector a client sends that this file lacks reaches the missing hook, instead of the host's
 // own _MTLDevice implementation.
 if(getenv("NMB_DEVICE_BASE_NSOBJECT"))base=[NSObject class];
#endif
#if TARGET_OS_IPHONE
 // PLJ110 runs original20H392/iOS16. The subclass adds no ivars and makes no
 // byte-offset accesses into Apple's base. Use its actual runtime layout.
 if(!base){NBLOG(@"native-metal: original _MTLDevice class unavailable");return nil;}
#endif
 if(!base)base=[NSObject class];
 Class cls=objc_allocateClassPair(base,"PLJ110GeneralMetalDevice",0);if(!cls)return nil;
 unsigned count=0;Method *methods=class_copyMethodList([NBDeviceMethods class],&count);
 for(unsigned i=0;i<count;i++)class_addMethod(cls,method_getName(methods[i]),method_getImplementation(methods[i]),method_getTypeEncoding(methods[i]));
 free(methods);
 class_addMethod(cls,@selector(respondsToSelector:),(IMP)deviceRespondsToSelector,
  method_getTypeEncoding(class_getInstanceMethod(base,@selector(respondsToSelector:))));
 installAnswers(cls);class_addProtocol(cls,@protocol(MTLDevice));
 // The original registration (_MTLAddDevice) asserts that a plugin's device conforms to Metal's private device protocol as well; the target's own
 // drivers get it from their IOGPU base class. Conformance only answers conformsToProtocol:, the methods are still looked up one by one.
 if(Protocol *spi=objc_getProtocol("MTLDeviceSPI"))class_addProtocol(cls,spi);
 // UniXNU's MPS object identity fix: MPS rejects a command buffer which does
 // not conform to MTLCommandBuffer before it even asks for userDictionary.
 static const char *const conformances[][2]={
  {"NBBuffer","MTLBuffer"},{"NBTexture","MTLTexture"},{"NBLibrary","MTLLibrary"},{"NBFunction","MTLFunction"},
  {"NBComputePipeline","MTLComputePipelineState"},{"NBRenderPipeline","MTLRenderPipelineState"},
  {"NBSampler","MTLSamplerState"},{"NBDepthStencil","MTLDepthStencilState"},{"NBEvent","MTLEvent"},
  {"NBSharedEvent","MTLSharedEvent"},{"NBFence","MTLFence"},{"NBQueue","MTLCommandQueue"},
  {"NBCommandBuffer","MTLCommandBuffer"},{"NBEncoder","MTLCommandEncoder"},
  {"NBComputeEncoder","MTLComputeCommandEncoder"},{"NBRenderEncoder","MTLRenderCommandEncoder"},
  {"NBBlitEncoder","MTLBlitCommandEncoder"},{"NBHeap","MTLHeap"},{"NBBinaryArchive","MTLBinaryArchive"}
 };
 for(const auto &c:conformances) {
  Class k=objc_getClass(c[0]);Protocol *pr=objc_getProtocol(c[1]);if(k&&pr)class_addProtocol(k,pr);
 }
 objc_registerClassPair(cls);
 gDeviceObject=[cls new];
 plj110WatchMemoryPressure();
 // Priming starts only here: the factory offers this device solely when
 // plj110_metal_render=1 and the render backend probed ready, so no other
 // process pays for the thread. NATIVE_METAL_NO_PRIME=1 opts out.
 plj110_prime_start((id<MTLDevice>)gDeviceObject,loader);
 return gDeviceObject;
}

// Bare AIR bitcode (no metallib wrapper), which Metal itself refuses: for the bridge's own fixtures only.
extern "C" id native_bridge_metal_library_with_air(const void *bytes,size_t length) {
 NmbLibrary *handle=gDevice?nmb_library_new(gDevice,bytes,length,true):nullptr;if(!handle)return nil;
 NBLibrary *library=[NBLibrary new];library.handle=handle;return library;
}
extern "C" bool native_bridge_metal_shader_cache_stats(NmbShaderCacheStats *out) {
 return gDevice && nmb_device_shader_cache_stats(gDevice,out);
}
extern "C" bool native_bridge_metal_work_stats(uint64_t out[10]) {
 return gDevice && nmb_device_work_stats(gDevice,out);
}

extern "C" size_t native_bridge_metal_status(char *out,size_t size) {
 std::lock_guard<std::mutex> lock(gProblemLock);
 return (size_t)snprintf(out,size,"c%llu/%llu d%llu p%llu x%llu R%llu D%llu F%llu M%llu C%llu B%llu %s | %s",(unsigned long long)gCommits.load(),(unsigned long long)gCommitFailures.load(),(unsigned long long)gCompleted.load(),
  (unsigned long long)gPipelines.load(),(unsigned long long)gProblems.load(),(unsigned long long)gPasses.load(),(unsigned long long)gDraws.load(),(unsigned long long)gFullScreenPasses.load(),(unsigned long long)(gBiggestPass.load()>>10),(unsigned long long)gDispatches.load(),(unsigned long long)gBlits.load(),gLastProblems[0],gLastProblems[1]);
}

static size_t native_bridge_metal_formats_locked(char *out,size_t size) {
 int n=snprintf(out,size,"tex x%llu f",(unsigned long long)gTextureRefusals.load());
 for(unsigned i=0;i<gFormatCount && n>0 && (size_t)n<size;i++)n+=snprintf(out+n,size-(size_t)n,"%u ",gFormats[i]);
 return n>0?(size_t)n:0;
}
// The benchmark's rows (native_bridge_metal_benchmark), kept for the telemetry table.
static std::mutex gBenchLock;
static char gBench[4][96];
static std::atomic<unsigned> gBenchRuns;
extern "C" size_t native_bridge_metal_benchmark(id device,const char *metallib,unsigned pairs,char *out,size_t size) {
 auto now=[]{return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);};
 // the first run fills rows 0-1 (Y, Y1), a later one rows 2-3 (Z, Z1), so a busy and an idle run are both kept
 const unsigned base=gBenchRuns++?2u:0u;
 auto put=[&](unsigned row,const char *format,auto... args){std::lock_guard<std::mutex> lock(gBenchLock);snprintf(gBench[base+row],sizeof gBench[base+row],format,args...);
  if(base)gBench[base+row][0]='Z';};
 // compute: a dependent integer chain (no memory), 100M steps
 uint64_t t=now(),x=0x9e3779b97f4a7c15ull;
 for(uint32_t i=0;i<100000000u;i++){x^=x<<13;x^=x>>7;x^=x<<17;}
 const uint64_t computeUs=(now()-t)/1000;
 // first touch: 32 MiB of fresh anonymous memory (the tablet's free memory is small), one store per 4 KiB page (the kernel's fault and zero-fill), then four memsets of it
 const size_t bytes=32u<<20;
 uint64_t faultUs=0,fillUs=0,shaUs=0;
 void *m=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
 if(m!=MAP_FAILED) {
  volatile uint8_t *b=(volatile uint8_t *)m;
  t=now();for(size_t at=0;at<bytes;at+=4096)b[at]=1;faultUs=(now()-t)/1000;
  t=now();for(int k=0;k<4;k++)memset(m,k,bytes);fillUs=(now()-t)/1000;
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  t=now();CC_SHA256(m,(CC_LONG)(16u<<20),digest);shaUs=(now()-t)/1000;
  x^=digest[0];
  munmap(m,bytes);
 }
 put(0,"Y cpu=%llums(100M) fault=%lluus/32MiB=%lluns/pg fill=%lluMB/s sha=%lluMB/s %llx",(unsigned long long)(computeUs/1000),
  (unsigned long long)faultUs,(unsigned long long)(faultUs*1000/8192),(unsigned long long)(fillUs?4ull*32*1000000/fillUs:0),
  (unsigned long long)(shaUs?16ull*1000000/shaUs:0),(unsigned long long)(x&0xf));
 // pipelines: the host tool's pairs, in its order
 uint64_t made=0,refused=0,createUs=0,createMax=0,drawUs=0,drawMax=0,libraryUs=0;
 @autoreleasepool {
  id<MTLDevice> dev=(id<MTLDevice>)device;NSError *error=nil;
  t=now();
  id<MTLLibrary> qc=metallib?[dev newLibraryWithURL:[NSURL fileURLWithPath:@(metallib)] error:&error]:nil;
  libraryUs=(now()-t)/1000;
  if(qc) {
   NSArray<NSString *> *names=qc.functionNames;
   id<MTLCommandQueue> queue=[dev newCommandQueue];
   MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
   td.usage=MTLTextureUsageRenderTarget;
   id<MTLTexture> target=[dev newTextureWithDescriptor:td];
   id<MTLBuffer> zeros=[dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
   unsigned n=0;
   for(NSString *name in names) {
    if(n>=pairs)break;
    id<MTLFunction> f=[qc newFunctionWithName:name];
    if(f.functionType!=MTLFunctionTypeVertex)continue;
    NSString *fragmentName=[name stringByReplacingOccurrencesOfString:@"_vert_" withString:@"_frag_"];
    if([fragmentName isEqualToString:name] || ![names containsObject:fragmentName])continue;
    ++n;
    MTLRenderPipelineDescriptor *d=[MTLRenderPipelineDescriptor new];
    d.vertexFunction=f;d.fragmentFunction=[qc newFunctionWithName:fragmentName];
    d.colorAttachments[0].pixelFormat=MTLPixelFormatBGRA8Unorm;
    t=now();
    id<MTLRenderPipelineState> state=[dev newRenderPipelineStateWithDescriptor:d error:&error];
    const uint64_t took=(now()-t)/1000;
    if(!state){++refused;continue;}
    ++made;createUs+=took;createMax=std::max(createMax,took);
    t=now();
    MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=target;pass.colorAttachments[0].loadAction=MTLLoadActionClear;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    id<MTLCommandBuffer> commands=[queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder=[commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:state];
    for(NSUInteger i=0;i<8;++i){[encoder setVertexBuffer:zeros offset:0 atIndex:i];[encoder setFragmentBuffer:zeros offset:0 atIndex:i];}
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];[commands commit];[commands waitUntilCompleted];
    const uint64_t drew=(now()-t)/1000;
    drawUs+=drew;drawMax=std::max(drawMax,drew);
   }
  }
 }
 put(1,"Y1 qc lib=%llums made=%llu refused=%llu create=%llums max=%llums draw=%llums max=%llums",(unsigned long long)(libraryUs/1000),
  (unsigned long long)made,(unsigned long long)refused,(unsigned long long)(createUs/1000),(unsigned long long)(createMax/1000),
  (unsigned long long)(drawUs/1000),(unsigned long long)(drawMax/1000));
 size_t at=0;
 if(out && size) {
  std::lock_guard<std::mutex> lock(gBenchLock);
  out[0]=0;for(unsigned r=base;r<base+2;r++)at+=(size_t)snprintf(out+at,size>at?size-at:0,"%s\n",gBench[r]);
 }
 return at;
}
// The telemetry table the plugin streams to the kernel's log: newline-separated rows of at most 90 characters.
extern "C" size_t native_bridge_metal_telemetry(char *out,size_t size) {
 if(!out||!size)return 0;
 size_t at=0;out[0]=0;
 auto row=[&](const char *format,auto... args){
  char text[200];int n=snprintf(text,sizeof text,format,args...);if(n<=0)return;if(n>90)n=90;
  if(at+(size_t)n+2>=size)return;memcpy(out+at,text,(size_t)n);at+=(size_t)n;out[at++]='\n';out[at]=0;};
 auto ms=[](uint64_t us){return (unsigned long long)(us/1000);};
 {std::lock_guard<std::mutex> lock(gBenchLock);for(unsigned r=0;r<4;r++)if(gBench[r][0])row("%.90s",gBench[r]);}
 row("S c%llu/%llu d%llu p%llu x%llu R%llu D%llu F%llu M%lluk C%llu B%llu",(unsigned long long)gCommits.load(),(unsigned long long)gCommitFailures.load(),
  (unsigned long long)gCompleted.load(),(unsigned long long)gPipelines.load(),(unsigned long long)gProblems.load(),(unsigned long long)gPasses.load(),
  (unsigned long long)gDraws.load(),(unsigned long long)gFullScreenPasses.load(),(unsigned long long)(gBiggestPass.load()>>10),
  (unsigned long long)gDispatches.load(),(unsigned long long)gBlits.load());
 row("T pipeline n=%llu total=%llums max=%llums",(unsigned long long)gTimePipeline.count.load(),ms(gTimePipeline.total.load()),ms(gTimePipeline.slowest.load()));
 row("T library n=%llu total=%llums max=%llums",(unsigned long long)gTimeLibrary.count.load(),ms(gTimeLibrary.total.load()),ms(gTimeLibrary.slowest.load()));
 row("T function n=%llu total=%llums max=%llums",
  (unsigned long long)gTimeFunction.count.load(),ms(gTimeFunction.total.load()),ms(gTimeFunction.slowest.load()));
 row("G ctc n=%llu p50<=%lluus p95<=%lluus p99<=%lluus max=%llums",(unsigned long long)gTimeEncodeToCommit.count.load(),
  (unsigned long long)timedPercentile(gTimeEncodeToCommit,50),(unsigned long long)timedPercentile(gTimeEncodeToCommit,95),
  (unsigned long long)timedPercentile(gTimeEncodeToCommit,99),ms(gTimeEncodeToCommit.slowest.load()));
 row("T submit n=%llu p95<=%lluus max=%llums",(unsigned long long)gTimeSubmit.count.load(),
  (unsigned long long)timedPercentile(gTimeSubmit,95),ms(gTimeSubmit.slowest.load()));
 row("T queue n=%llu p95<=%lluus max=%llums",(unsigned long long)gTimeQueue.count.load(),
  (unsigned long long)timedPercentile(gTimeQueue,95),ms(gTimeQueue.slowest.load()));
 uint64_t inflight=0;@synchronized(gInFlight){inflight=gInFlight.count;}
 row("Q inflight max=%llu now=%llu",(unsigned long long)gInFlightMax.load(),(unsigned long long)inflight);
 {char fr[128];if(plj110_frame_metrics_snapshot(fr,sizeof fr,nowUs(),(uint64_t)gCommits.load()))row("%s",fr);}
 row("J scheduled wait n=%llu total=%llums max=%llums",(unsigned long long)gTimeWaitScheduled.count.load(),ms(gTimeWaitScheduled.total.load()),ms(gTimeWaitScheduled.slowest.load()));
 row("J completed wait n=%llu total=%llums max=%llums",(unsigned long long)gTimeWaitCompleted.count.load(),ms(gTimeWaitCompleted.total.load()),ms(gTimeWaitCompleted.slowest.load()));
 row("J resource wait n=%llu total=%llums max=%llums",(unsigned long long)gTimeResourceWait.count.load(),ms(gTimeResourceWait.total.load()),ms(gTimeResourceWait.slowest.load()));
 row("J resource checks=%llu skipped=%llu",(unsigned long long)gResourceChecks.load(),(unsigned long long)gResourceSkipped.load());
 row("%s","J surface cache ownership=native-kernel");
 // The runtime's VkPipeline makings (the creation log, METAL2VULKAN_LOG_PIPELINES; they happen at draws, not at the state's creation) and
 // its shader cache: where the driver's compile time goes.
 uint64_t work[10]={};
 if(gDevice && nmb_device_work_stats(gDevice,work)) {
  row("V vkpipe n=%llu total=%llums max=%llums waited=%llums failed=%llu",
   (unsigned long long)work[0],ms(work[1]),ms(work[2]),ms(work[3]),(unsigned long long)work[4]);
  row("V cache hit%llu miss%llu wr%llu | msg i%llu w%llu",(unsigned long long)work[7],(unsigned long long)work[8],(unsigned long long)work[9],(unsigned long long)work[5],
   (unsigned long long)work[6]);
  char warning[200];size_t n=nmb_last_warning(warning,sizeof warning);
  if(n){row("W %.86s",warning);if(n>86)row("Wb %.86s",warning+86);}
 }
 {
  std::lock_guard<std::mutex> lock(gProblemLock);
  char formats[160];native_bridge_metal_formats_locked(formats,sizeof formats);row("F %.86s",formats);
  row("P0 %.86s",gLastProblems[0]);row("P0b %.86s",strlen(gLastProblems[0])>86?gLastProblems[0]+86:"");
  row("P1 %.86s",gLastProblems[1]);row("P1b %.86s",strlen(gLastProblems[1])>86?gLastProblems[1]+86:"");
 }
 {
  std::lock_guard<std::mutex> lock(gCommitLock);
  const uint32_t newest=(uint32_t)gCommits.load();
  row("%s","Q timing v2: per-buffer API counts; ctc=commit-to-callback; age includes caller idle");
  for(uint32_t k=0;k<20 && k<newest;k++) {
   const CommitRecord &r=gCommitRing[(newest-k)%32];
   if(r.index!=newest-k)continue;
   row("K%u t=%llu.%03llus rp%u dr%u kpx%llu cs%u bl%u ctc=%lluus",r.index,(unsigned long long)(r.committedUs/1000000),(unsigned long long)((r.committedUs/1000)%1000),
    r.work.passes,r.work.draws,(unsigned long long)(r.work.pixels>>10),r.work.dispatches,r.work.blits,(unsigned long long)r.callbackUs);
   if(k<4)row("E%u age=%lluus scheduled=%lldus",r.index,(unsigned long long)r.ageUs,(long long)r.scheduledUs);
  }
 }
 return at;
}

extern "C" size_t native_bridge_metal_formats(char *out,size_t size) {
 std::lock_guard<std::mutex> lock(gProblemLock);
 return native_bridge_metal_formats_locked(out,size);
}
