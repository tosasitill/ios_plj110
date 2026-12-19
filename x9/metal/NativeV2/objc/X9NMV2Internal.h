// SPDX-License-Identifier: MIT
// Private interfaces shared by the X9 NativeMetal V2 ObjC++ translation units.
#pragma once
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <atomic>
#include <mutex>
#include <vector>
#include "x9nm.h"

#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#pragma clang diagnostic ignored "-Wincomplete-implementation"

extern "C" bool x9nmv2_diagnostics(void);
extern "C" void x9nmv2_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

@class X9NMV2SharedEvent;

@interface X9NMV2State : NSObject {
@public
    X9nmDevice *_dev;
    X9nmDeviceInfo _info;
    uint32_t _acceleratorPort;
    uint64_t _registryID;
    id _acceleratorService;
    __weak id _deviceWrapper;
    dispatch_queue_t _completion; // serial: completion handlers run in commit-completion order
    NSHashTable<X9NMV2SharedEvent *> *_listenedEvents;
    std::mutex _listenLock;
    NSMapTable *_surfaceRoots;   // IOSurface (weak) -> X9NMV2SurfaceRoot (weak): one root import per surface
    std::mutex _surfaceLock;
    dispatch_source_t _pressure; // memory pressure -> x9nm_device_trim
}
@end

extern "C" X9NMV2State *x9nmv2_state(id device);
extern "C" NSString *x9nmv2_last_error(X9NMV2State *st);
extern "C" void x9nmv2_poll_listeners(X9NMV2State *st);
extern "C" bool x9nmv2_surface_events_enabled(void);

@interface X9NMV2Object : NSObject {
@public
    id<MTLDevice> _device;
}
@property(copy, atomic) NSString *label;
@end

@interface X9NMV2Event : X9NMV2Object <MTLEvent> {
@public
    uint32_t _event;
}
@end

@interface X9NMV2Listener : NSObject {
@public
    MTLSharedEventListener *_listener;
    uint64_t _value;
    MTLSharedEventNotificationBlock _block;
}
@end

@interface X9NMV2SharedEvent : X9NMV2Event <MTLSharedEvent> {
@public
    std::mutex _lock;
    NSMutableArray<X9NMV2Listener *> *_listeners;
    id _surface;     // IOSurfaceSharedEvent backing cross-process handles (nil: process-local only)
    BOOL _imported;  // created from a handle: remote signals are forwarded into the local event
}
@end

@interface X9NMV2CommandQueue : X9NMV2Object <MTLCommandQueue> {
@public
    uint32_t _queue;
    NSUInteger _maxCommandBufferCount;
    dispatch_semaphore_t _inflight;
    dispatch_queue_t _waiter;             // serial: completion waits in commit order (Metal: handlers in queue order)
    NSMutableArray *_residencySets;
    // _MTLCommandQueue SPI state (QuartzCore / mediaserverd set these right after creation; 499).
    dispatch_queue_t _submissionQueue, _completionQueue;
    NSUInteger _gpuPriority, _backgroundGPUPriority, _qosLevel, _listIndex, _statLocations, _statOptions;
    int _backgroundTrackingPID;
    BOOL _executionDisabled, _skipRender, _profilingEnabled, _statEnabled;
}
@end

@interface X9NMV2CommandBuffer : X9NMV2Object <MTLCommandBuffer> {
@public
    X9NMV2CommandQueue *_queue;
    X9nmBatch *_batch;
    X9nmFenceToken _fence;
    std::atomic<MTLCommandBufferStatus> _status;
    NSError *_error;
    BOOL _retainedReferences;
    MTLCommandBufferErrorOption _errorOptions;
    NSMutableArray<MTLCommandBufferHandler> *_scheduled;
    NSMutableArray<MTLCommandBufferHandler> *_completed;
    dispatch_semaphore_t _scheduledSem;
    dispatch_semaphore_t _completedSem;
    NSMutableArray<NSString *> *_debugGroups;
    NSString *_refusal;
    std::mutex _lock;
    struct X9NMV2Recording *_recording;   // OE: encoder recording (X9NMV2Encoders.mm)
    std::atomic<bool> _slotReturned;      // queue _inflight slot given back (finish or dealloc)
}
@end

// ---- Phase 2 resources (X9NMV2Resources.mm)

@class X9NMV2SurfaceRoot;

@interface X9NMV2Resource : X9NMV2Object {
@public
    uint64_t _id;               // x9nm resource id (0: a view or memoryless; memory owned elsewhere)
    X9nmResourceInfo _info;
    MTLResourceOptions _options;
    id<MTLHeap> _heap;          // retained: suballocated memory keeps its heap alive
    id _owner;                  // parent buffer/texture/surface root whose memory this aliases
    uint64_t _gpuVA;            // base GPU address of this object's bytes
    uint8_t *_cpu;              // CPU address (NULL: private, memoryless or discarded)
    uint64_t _length;
}
- (uint64_t)x9nmv2_resourceID;  // the id a batch must name (owner's id for views)
@end

@interface X9NMV2Buffer : X9NMV2Resource <MTLBuffer>
// -didModifyRange: is macOS-only in the iOS SDK; internal callers use this name.
- (void)x9nmv2_didModifyRange:(NSRange)range;
@end

@interface X9NMV2Texture : X9NMV2Resource <MTLTexture> {
@public
    MTLTextureType _type;
    MTLPixelFormat _format;
    NSUInteger _width, _height, _depth, _levels, _samples, _arrayLength;
    MTLTextureUsage _usage;
    MTLTextureSwizzleChannels _swizzle;
    BOOL _framebufferOnly, _gpuOptimized;
    uint32_t _layout;           // X9NM_IMAGE_LAYOUT_*
    X9nmTextureLayout _tl;
    // IOSurface-backed
    IOSurfaceRef _iosurface;
    NSUInteger _plane;
    X9NMV2SurfaceRoot *_root;
    // buffer-backed linear texture
    id<MTLBuffer> _buffer;
    NSUInteger _bufferOffset, _bufferBytesPerRow;
    // views
    id<MTLTexture> _parent;
    NSUInteger _parentLevel, _parentSlice;
    // lock-free cached default-format texture view handle (0 until first lookup)
    std::atomic<uint64_t> _defaultViewHandle;
    // Combined private YCbCr formats (500/540) over a two-plane 420v/420f IOSurface: the
    // backing allocation holds an RGBA8 conversion of the surface (Mali has no combined
    // YCbCr sampler here), refreshed when the surface seed changes. _format stays 500/540;
    // texture views are planned as RGBA8Unorm.
    // PVRTC1 (160..167) over an RGBA8/RGBA8_sRGB linear backing: _format stays PVRTC,
    // upload CPU-decodes (x9nm_pvrtc_decode), views are planned as the backing format.
    BOOL _pvrtcDecoded;
    BOOL _ycbcrConverted;
    uint32_t _ycbcrSeed;
    BOOL _ycbcrSeedValid;
}
- (void)x9nmv2_refreshYcbcr;   // no-op unless _ycbcrConverted and the IOSurface seed moved
@end

@interface X9NMV2SurfaceRoot : NSObject {
@public
    id<MTLDevice> _device;
    IOSurfaceRef _surface;      // retained
    X9nmSurfaceImport _import;
    std::atomic<uint32_t> _lastSeed;
    std::atomic<bool> _seedValid;
}
- (void)prepareForGPU;          // IOSurfaceGetSeed -> x9nm_iosurface_sync
- (void)didCompleteGPUWrite;    // x9nm_iosurface_writeback after the writing command buffer completed
@end

@interface X9NMV2Heap : X9NMV2Object <MTLHeap> {
@public
    uint64_t _id;
    X9nmResourceInfo _info;
    MTLHeapDescriptor *_desc;
    MTLPurgeableState _purgeable;
}
@end

extern "C" void x9nmv2_resources_attach(id device);

// Template class whose methods (incl. categories in other files) are copied onto X9NMV2MetalDevice.
@interface X9NMV2DeviceMethods : NSObject
@end

/* ---- OE: encoders, pipelines, library, compiler, states (Phase 4) ---- */
// Files: X9NMV2Encoders.mm, X9NMV2Pipelines.mm, X9NMV2Library.mm, X9NMV2Compiler.mm, X9NMV2States.mm.
// None of this has been compiled yet (no iOS SDK on the Linux host).
#include "../cpp/include/x9nm_compiler.h"

struct X9NMV2Recording;                     // per command buffer: X9nmRecorder + flags + keep-alive (Encoders.mm)

// Command buffer hooks called from X9NativeMetalV2.mm.
extern "C" id x9nmv2_cb_render_encoder(X9NMV2CommandBuffer *cb, MTLRenderPassDescriptor *d);
extern "C" id x9nmv2_cb_compute_encoder(X9NMV2CommandBuffer *cb, MTLDispatchType type, MTLComputePassDescriptor *d);
extern "C" id x9nmv2_cb_blit_encoder(X9NMV2CommandBuffer *cb, MTLBlitPassDescriptor *d);
extern "C" bool x9nmv2_cb_event(X9NMV2CommandBuffer *cb, uint32_t event, uint64_t value, bool signal);
extern "C" void x9nmv2_cb_will_commit(X9NMV2CommandBuffer *cb);   // sets cb->_refusal for an open encoder; IOSurface seed sync
// Consumes batch. Recorded work (or events) -> x9nm_batch_commit_recorded, otherwise x9nm_batch_commit.
extern "C" int32_t x9nmv2_cb_commit(X9NMV2CommandBuffer *cb, X9nmBatch *batch, X9nmFenceToken *out_fence);
extern "C" void x9nmv2_cb_dealloc(X9NMV2CommandBuffer *cb);
// Recording helpers other owners may use (e.g. OX parallel/deferred encoders, KP present).
extern "C" X9nmResourceToken x9nmv2_token(id resource);            // id 0: not one of ours / memoryless
extern "C" void x9nmv2_cb_keep(X9NMV2CommandBuffer *cb, id object); // held through confirmed completion and its handlers
extern "C" void x9nmv2_cb_refuse(X9NMV2CommandBuffer *cb, NSString *why); // first refusal wins, counted

@interface X9NMV2Fence : X9NMV2Object <MTLFence> {
@public
    uint32_t _fence;            // fence id in X9nmFenceDependency.token.queue_id (FENCE_UPDATE / FENCE_WAIT)
}
@end

// ---- compiler (X9NMV2Compiler.mm): one X9nmCompiler + X9nmCache per device
@interface X9NMV2Shader : NSObject {
@public
    id<MTLDevice> _device;
    uint64_t _handle;           // x9nm_shader_create
    X9nmCompileResult _result;  // owns binary + reflection arrays (x9nm_result_free in dealloc)
    uint32_t _source;           // X9nmcCacheSource
    NSString *_name;
}
@end

@class X9NMV2Function;
typedef struct X9NMV2StageRequest {
    X9NMV2Function *function;   // weak use only for the call
    const X9nmVertexDescriptor *vertex_descriptor;
    uint32_t color_formats[8], depth_format, stencil_format, sample_count;
    uint32_t local_size[3];
    const uint8_t *vs_varying_layout; size_t vs_varying_layout_size;
    NSArray *linked;            // id<MTLFunction> (MTLLinkedFunctions functions + privateFunctions)
    NSArray *archives;          // id<MTLBinaryArchive>
    BOOL fail_on_archive_miss;
    uint32_t compile_flags;     // X9NMC_FLAG_* added to the compile (fragment: X9NMC_FLAG_BLEND_DESCRIPTORS when a blend shader is needed)
    id store_archive;           // X9NMV2BinaryArchive: addXPipelineFunctionsWithDescriptor: stores the result there
} X9NMV2StageRequest;
// nil + *error on failure (counted per shader name, see x9nmv2_compiler_failures).
extern "C" X9NMV2Shader *x9nmv2_compile_stage(id device, const X9NMV2StageRequest *req, NSError **error);
extern "C" NSData *x9nmv2_compile_msl(id device, NSString *source, MTLCompileOptions *options, NSString **warnings, NSError **error);
extern "C" X9nmCompiler *x9nmv2_compiler(id device);
extern "C" X9nmCache *x9nmv2_compiler_cache(id device);
extern "C" void x9nmv2_compiler_attach(id device);                  // creates compiler/cache, installs meta ops
extern "C" NSArray<NSString *> *x9nmv2_compiler_failures(void);    // "name: count status detail"
extern "C" size_t x9nmv2_compiler_status(char *out, size_t size);
extern "C" bool x9nmv2_shader_info(const X9nmReflection *r, X9nmShaderInfo *out);   // false: exceeds X9nmShaderInfo limits
extern "C" NSError *x9nmv2_error(NSString *domain, NSInteger code, NSString *what);

// ---- library / function (X9NMV2Library.mm)
@interface X9NMV2Library : X9NMV2Object <MTLLibrary> {
@public
    NSData *_metallib;          // MTLB bytes (immutable)
    uint64_t _libraryId;        // unique monotonic id for immutable _metallib
    NSArray<NSString *> *_names, *_externNames;
    NSDictionary<NSString *, NSNumber *> *_stages;   // name -> MTLFunctionType
    NSString *_installName;
}
@end

@interface X9NMV2Function : X9NMV2Object <MTLFunction> {
@public
    X9NMV2Library *_library;
    NSString *_name;             // Original metallib entry for AIR and reflection.
    NSString *_specializedName;  // Optional exported symbol for a visible specialization.
    MTLFunctionType _functionType;
    std::vector<X9nmFunctionConstant> _constants;   // specialization values (sorted by index)
    MTLFunctionOptions _options;
    NSDictionary *_constantsDictionary;             // lazily, MTLFunctionConstant subclasses
}
@end
extern "C" X9NMV2Library *x9nmv2_library_with_metallib(id device, NSData *metallib, NSError **error);
// Reflection object graph (MTLArgument / MTLStructType / ... subclasses) of one function, from the AIR metadata.
extern "C" NSArray *x9nmv2_function_arguments(X9NMV2Function *fn, NSError **error);

// ---- pipelines (X9NMV2Pipelines.mm)
@interface X9NMV2RenderPipelineState : X9NMV2Object <MTLRenderPipelineState> {
@public
    uint64_t _pipeline;
    X9NMV2Shader *_vs, *_fs;
    BOOL _supportICB;
    uint32_t _colorFormats[8], _depthFormat, _stencilFormat, _sampleCount, _imageblockSampleLength;
}
@end

@interface X9NMV2ComputePipelineState : X9NMV2Object <MTLComputePipelineState> {
@public
    uint64_t _pipeline;
    X9NMV2Shader *_cs;
    NSUInteger _maxThreads, _executionWidth, _staticThreadgroupMemory;
    BOOL _supportICB;
}
@end

@interface X9NMV2BinaryArchive : X9NMV2Object <MTLBinaryArchive> {
@public
    X9nmCache *_cache;          // private user dir (entries added here) + the archive file as a seed pack
    NSString *_dir;
    NSURL *_url;
    std::mutex _lock;
}
@end

// ---- states (X9NMV2States.mm)
@interface X9NMV2SamplerState : X9NMV2Object <MTLSamplerState> {
@public
    uint64_t _handle;
    uint8_t _descriptor[32];
    uint64_t _resourceID;
    MTLSamplerDescriptor *_desc;
}
@end

@interface X9NMV2DepthStencilState : X9NMV2Object <MTLDepthStencilState> {
@public
    uint64_t _handle;
    MTLDepthStencilDescriptor *_desc;
}
@end

// Lazily created x9nm texture view of an X9NMV2Texture (key: pixel format; 0 = the texture's own).
// Returns 0 (and logs once) when the texture cannot be described. descriptor_out / resource_id may be NULL.
extern "C" uint64_t x9nmv2_texture_view(id texture, MTLPixelFormat format, uint8_t descriptor_out[32], uint64_t *resource_id);
extern "C" MTLResourceID x9nmv2_texture_gpu_resource_id(id texture);   // Tier-2 bindless id (descriptor heap index)

/* ---- OX: argument encoders, function tables, parallel/deferred encoders (Phase 6) ---- */
// Files: X9NMV2ArgumentEncoder.mm, X9NMV2FunctionTables.mm, X9NMV2ParallelDeferred.mm; plain C++
// cores in X9NMV2OXCore.h (host-tested by tools/tests/test_ox_host.cpp). Not compiled yet.

// Argument encoders (Tier 2, docs/binding-model.md). From reflection: a struct type whose members
// carry compiler offsets (MTLFunction newArgumentEncoderWithBufferIndex:, MTLBufferBinding);
// encodedLength 0 = derived from the members. From descriptors: newArgumentEncoderWithArguments:.
extern "C" id<MTLArgumentEncoder> x9nmv2_argument_encoder_with_struct(id device, MTLStructType *type, NSUInteger encodedLength, NSUInteger alignment);
extern "C" id<MTLArgumentEncoder> x9nmv2_argument_encoder_with_arguments(id device, NSArray<MTLArgumentDescriptor *> *arguments);
extern "C" id<MTLArgumentEncoder> x9nmv2_argument_encoder_with_function(X9NMV2Function *fn, NSUInteger bufferIndex);

// Function handles and visible function tables (pipeline states call these from
// functionHandleWithFunction:(stage:) / newVisibleFunctionTableWithDescriptor:(stage:)).
// shader: the x9nm shader handle of the function when known (0: a unique id is assigned). Table
// entries are the handles' gpuResourceID values; supportsFunctionPointers stays NO, so no shader
// calls through a table. The table object implements X9NMV2FunctionTableBacking (its buffer).
extern "C" id<MTLFunctionHandle> x9nmv2_function_handle(id device, id<MTLFunction> function, uint64_t shader);
extern "C" id<MTLVisibleFunctionTable> x9nmv2_visible_function_table(id device, MTLVisibleFunctionTableDescriptor *descriptor);

// Parallel render encoder (command buffer hook). Each sub-encoder is an X9NMV2RenderEncoder on a
// private child command buffer (its own recorder), wrapped by X9NMV2DeferredRenderEncoder. At
// endEncoding the parent opens the real pass on the command buffer and asks the encoder owner to
// splice every child's pass body into it, in creation order, through
//     extern "C" bool x9nmv2_cb_adopt_child(X9NMV2CommandBuffer *parent, X9NMV2CommandBuffer *child);
// (OE, X9NMV2Encoders.mm: x9nmv2::splice_pass_body + merge of keep / IOSurface roots / flags;
// false = refused). It is looked up at run time, so a tree without it links and the parallel
// encoder refuses honestly (nil, counted) instead.
extern "C" id x9nmv2_cb_parallel_render_encoder(X9NMV2CommandBuffer *cb, MTLRenderPassDescriptor *d);

// Counted refusals of the OX surfaces (one status line for the plugin report).
extern "C" void x9nmv2_ox_refuse(const char *what);
extern "C" size_t x9nmv2_ox_status(char *out, size_t size);

/* ---- KP: present (Phase 5; objc/X9NMV2Present.mm, docs/present.md) ---- */
// mode: 0 presentDrawable, 1 presentDrawable:atTime:, 2 presentDrawable:afterMinimumDuration:.
// Records the present on the command buffer; path is chosen here (classify), refusals fail the buffer.
extern "C" void x9nmv2_present_drawable(X9NMV2CommandBuffer *cb, id<MTLDrawable> drawable, uint32_t mode, CFTimeInterval when);
// Called after the buffer's final submission is queued (fence = its commit token); queues the presents.
extern "C" void x9nmv2_present_committed(X9NMV2CommandBuffer *cb, X9nmFenceToken fence);
// One status fragment for x9nmv2_status (writes its own leading space).
extern "C" size_t x9nmv2_present_status(char *out, size_t size);
// Records the drawable -> scan-out copy into the buffer (before commit). False: source not expressible; the buffer is not refused here.
extern "C" bool x9nmv2_cb_resolve_to_scanout(X9NMV2CommandBuffer *cb, id<MTLTexture> src, uint64_t scanout, uint32_t width, uint32_t height);
/* ---- end KP: present ---- */
