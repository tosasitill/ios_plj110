// SPDX-License-Identifier: MIT
// Private interfaces shared by the PLJ110 NativeMetal V2 ObjC++ translation units.
#pragma once
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <atomic>
#include <mutex>
#include <vector>
#include "plj110nm.h"

#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#pragma clang diagnostic ignored "-Wincomplete-implementation"

extern "C" bool plj110nmv2_diagnostics(void);
extern "C" void plj110nmv2_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// PLJ110RenderScope operations (match PLJ110RenderScopeOperation in PLJ110RenderABI.h).
enum PLJ110NMV2ScopeOp : uint32_t {
    kPLJ110ScopeRegister = 1u,
    kPLJ110ScopeUnregister = 2u,
    kPLJ110ScopeAcquire = 3u,
    kPLJ110ScopeRelease = 4u,
    kPLJ110ScopeHoldAll = 5u,
    kPLJ110ScopeReleaseAll = 6u,
};
extern "C" bool plj110nmv2_cache_scope(uint32_t operation, uint64_t address, uint64_t bytes);
extern "C" size_t plj110nmv2_cache_scope_status(char *out, size_t size);

@class PLJ110NMV2SharedEvent;

@interface PLJ110NMV2State : NSObject {
@public
    PLJ110NmDevice *_dev;
    PLJ110NmDeviceInfo _info;
    uint32_t _acceleratorPort;
    uint64_t _registryID;
    id _acceleratorService;
    __weak id _deviceWrapper;
    dispatch_queue_t _completion; // serial: completion handlers run in commit-completion order
    NSHashTable<PLJ110NMV2SharedEvent *> *_listenedEvents;
    std::mutex _listenLock;
    NSMapTable *_surfaceRoots;   // IOSurface (weak) -> PLJ110NMV2SurfaceRoot (weak): one root import per surface
    std::mutex _surfaceLock;
    dispatch_source_t _pressure; // memory pressure -> plj110nm_device_trim
}
@end

extern "C" PLJ110NMV2State *plj110nmv2_state(id device);
extern "C" NSString *plj110nmv2_last_error(PLJ110NMV2State *st);
extern "C" void plj110nmv2_poll_listeners(PLJ110NMV2State *st);
extern "C" bool plj110nmv2_surface_events_enabled(void);

@interface PLJ110NMV2Object : NSObject {
@public
    id<MTLDevice> _device;
}
@property(copy, atomic) NSString *label;
@end

@interface PLJ110NMV2Event : PLJ110NMV2Object <MTLEvent> {
@public
    uint32_t _event;
}
@end

@interface PLJ110NMV2Listener : NSObject {
@public
    MTLSharedEventListener *_listener;
    uint64_t _value;
    MTLSharedEventNotificationBlock _block;
}
@end

@interface PLJ110NMV2SharedEvent : PLJ110NMV2Event <MTLSharedEvent> {
@public
    std::mutex _lock;
    NSMutableArray<PLJ110NMV2Listener *> *_listeners;
    id _surface;     // IOSurfaceSharedEvent backing cross-process handles (nil: process-local only)
    BOOL _imported;  // created from a handle: remote signals are forwarded into the local event
}
@end

@interface PLJ110NMV2CommandQueue : PLJ110NMV2Object <MTLCommandQueue> {
@public
    uint32_t _queue;
    NSUInteger _maxCommandBufferCount;
    dispatch_semaphore_t _inflight;
    dispatch_queue_t _submitter;          // serial: async commit offload in strict per-queue FIFO order
    dispatch_queue_t _waiter;             // serial: completion waits in commit order (Metal: handlers in queue order)
    NSMutableArray *_residencySets;
    // _MTLCommandQueue SPI state (QuartzCore / mediaserverd set these right after creation; 499).
    dispatch_queue_t _submissionQueue, _completionQueue;
    NSUInteger _gpuPriority, _backgroundGPUPriority, _qosLevel, _listIndex, _statLocations, _statOptions;
    int _backgroundTrackingPID;
    BOOL _executionDisabled, _skipRender, _profilingEnabled, _statEnabled;
}
@end

@interface PLJ110NMV2CommandBuffer : PLJ110NMV2Object <MTLCommandBuffer> {
@public
    PLJ110NMV2CommandQueue *_queue;
    PLJ110NmBatch *_batch;
    PLJ110NmFenceToken _fence;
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
    struct PLJ110NMV2Recording *_recording;   // OE: encoder recording (PLJ110NMV2Encoders.mm)
    std::atomic<bool> _slotReturned;      // queue _inflight slot given back (finish or dealloc)
}
@end

// ---- Phase 2 resources (PLJ110NMV2Resources.mm)

@class PLJ110NMV2SurfaceRoot;

@interface PLJ110NMV2Resource : PLJ110NMV2Object {
@public
    uint64_t _id;               // plj110nm resource id (0: a view or memoryless; memory owned elsewhere)
    PLJ110NmResourceInfo _info;
    MTLResourceOptions _options;
    id<MTLHeap> _heap;          // retained: suballocated memory keeps its heap alive
    id _owner;                  // parent buffer/texture/surface root whose memory this aliases
    uint64_t _gpuVA;            // base GPU address of this object's bytes
    uint8_t *_cpu;              // CPU address (NULL: private, memoryless or discarded)
    uint64_t _length;
    uint64_t _scopeBase;        // host-imported page-aligned address registered in PLJ110RenderScope (0: none)
    uint64_t _scopeBytes;       // host-imported page-aligned length registered in PLJ110RenderScope
    BOOL _scopeImported;        // YES for host no-copy imports (even if Register refused -> forces HoldAll)
}
- (uint64_t)plj110nmv2_resourceID;  // the id a batch must name (owner's id for views)
@end

@interface PLJ110NMV2Buffer : PLJ110NMV2Resource <MTLBuffer>
// -didModifyRange: is macOS-only in the iOS SDK; internal callers use this name.
- (void)plj110nmv2_didModifyRange:(NSRange)range;
@end

@interface PLJ110NMV2Texture : PLJ110NMV2Resource <MTLTexture> {
@public
    MTLTextureType _type;
    MTLPixelFormat _format;
    NSUInteger _width, _height, _depth, _levels, _samples, _arrayLength;
    MTLTextureUsage _usage;
    MTLTextureSwizzleChannels _swizzle;
    BOOL _framebufferOnly, _gpuOptimized;
    uint32_t _layout;           // PLJ110NM_IMAGE_LAYOUT_*
    PLJ110NmTextureLayout _tl;
    // IOSurface-backed
    IOSurfaceRef _iosurface;
    NSUInteger _plane;
    PLJ110NMV2SurfaceRoot *_root;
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
    // upload CPU-decodes (plj110nm_pvrtc_decode), views are planned as the backing format.
    BOOL _pvrtcDecoded;
    BOOL _ycbcrConverted;
    uint32_t _ycbcrSeed;
    BOOL _ycbcrSeedValid;
}
- (void)plj110nmv2_refreshYcbcr;   // no-op unless _ycbcrConverted and the IOSurface seed moved
@end

@interface PLJ110NMV2SurfaceRoot : NSObject {
@public
    id<MTLDevice> _device;
    IOSurfaceRef _surface;      // retained
    PLJ110NmSurfaceImport _import;
    std::atomic<uint32_t> _lastSeed;
    std::atomic<bool> _seedValid;
    uint64_t _scopeBase;        // page-aligned IOSurface base registered in PLJ110RenderScope
    uint64_t _scopeBytes;       // page-aligned IOSurface extent registered in PLJ110RenderScope
}
- (void)prepareForGPU;          // IOSurfaceGetSeed -> plj110nm_iosurface_sync
- (void)didCompleteGPUWrite;    // plj110nm_iosurface_writeback after the writing command buffer completed
@end

@interface PLJ110NMV2Heap : PLJ110NMV2Object <MTLHeap> {
@public
    uint64_t _id;
    PLJ110NmResourceInfo _info;
    MTLHeapDescriptor *_desc;
    MTLPurgeableState _purgeable;
}
@end

extern "C" void plj110nmv2_resources_attach(id device);

// Template class whose methods (incl. categories in other files) are copied onto PLJ110NMV2MetalDevice.
@interface PLJ110NMV2DeviceMethods : NSObject
@end

/* ---- OE: encoders, pipelines, library, compiler, states (Phase 4) ---- */
// Files: PLJ110NMV2Encoders.mm, PLJ110NMV2Pipelines.mm, PLJ110NMV2Library.mm, PLJ110NMV2Compiler.mm, PLJ110NMV2States.mm.
// None of this has been compiled yet (no iOS SDK on the Linux host).
#include "../cpp/include/plj110nm_compiler.h"

struct PLJ110NMV2Recording;                     // per command buffer: PLJ110NmRecorder + flags + keep-alive (Encoders.mm)

// Command buffer hooks called from PLJ110NativeMetalV2.mm.
extern "C" id plj110nmv2_cb_render_encoder(PLJ110NMV2CommandBuffer *cb, MTLRenderPassDescriptor *d);
extern "C" id plj110nmv2_cb_compute_encoder(PLJ110NMV2CommandBuffer *cb, MTLDispatchType type, MTLComputePassDescriptor *d);
extern "C" id plj110nmv2_cb_blit_encoder(PLJ110NMV2CommandBuffer *cb, MTLBlitPassDescriptor *d);
extern "C" bool plj110nmv2_cb_event(PLJ110NMV2CommandBuffer *cb, uint32_t event, uint64_t value, bool signal);
extern "C" void plj110nmv2_cb_will_commit(PLJ110NMV2CommandBuffer *cb);   // sets cb->_refusal for an open encoder; IOSurface seed sync
// Consumes batch. Recorded work (or events) -> plj110nm_batch_commit_recorded, otherwise plj110nm_batch_commit.
extern "C" int32_t plj110nmv2_cb_commit(PLJ110NMV2CommandBuffer *cb, PLJ110NmBatch *batch, PLJ110NmFenceToken *out_fence);
extern "C" void plj110nmv2_cb_dealloc(PLJ110NMV2CommandBuffer *cb);
// Recording helpers other owners may use (e.g. OX parallel/deferred encoders, KP present).
extern "C" PLJ110NmResourceToken plj110nmv2_token(id resource);            // id 0: not one of ours / memoryless
extern "C" void plj110nmv2_cb_keep(PLJ110NMV2CommandBuffer *cb, id object); // held through confirmed completion and its handlers
extern "C" void plj110nmv2_cb_refuse(PLJ110NMV2CommandBuffer *cb, NSString *why); // first refusal wins, counted

// ---- counter sample buffers (PLJ110NMV2Counters.mm): MTLCommonCounterSetTimestamp only,
// sampled by the Mali CSF STORE_STATE TIMESTAMP instruction into a backing MTLBuffer
// (raw arch-timer ticks; converted to nanoseconds on resolve).
@interface PLJ110NMV2CounterSampleBuffer : PLJ110NMV2Object <MTLCounterSampleBuffer> {
@public
    id<MTLBuffer> _backing;     // sampleCount u64 slots, prefilled MTLCounterErrorValue
    NSUInteger _sampleCount;
    MTLStorageMode _storageMode;
}
@end
// The backing buffer + sample count of one of ours; nil for a foreign sample buffer.
extern "C" id<MTLBuffer> plj110nmv2_counter_backing(id sampleBuffer, NSUInteger *sampleCount);
// Raw Mali timestamp ticks -> Metal nanoseconds at the device caps frequency
// (MTLCounterErrorValue passes through; saturates below the error sentinel).
extern "C" uint64_t plj110nmv2_counter_ticks_to_ns(id device, uint64_t ticks);
// In-place ticks -> ns for a resolved range in a CPU-visible destination buffer.
extern "C" void plj110nmv2_counter_convert_in_place(id device, uint64_t *values, NSUInteger count);

@interface PLJ110NMV2Fence : PLJ110NMV2Object <MTLFence> {
@public
    uint32_t _fence;            // fence id in PLJ110NmFenceDependency.token.queue_id (FENCE_UPDATE / FENCE_WAIT)
}
@end

// ---- compiler (PLJ110NMV2Compiler.mm): one PLJ110NmCompiler + PLJ110NmCache per device
@interface PLJ110NMV2Shader : NSObject {
@public
    id<MTLDevice> _device;
    uint64_t _handle;           // plj110nm_shader_create
    PLJ110NmCompileResult _result;  // owns binary + reflection arrays (plj110nm_result_free in dealloc)
    uint32_t _source;           // PLJ110NmcCacheSource
    NSString *_name;
}
@end

@class PLJ110NMV2Function;
typedef struct PLJ110NMV2StageRequest {
    PLJ110NMV2Function *function;   // weak use only for the call
    const PLJ110NmVertexDescriptor *vertex_descriptor;
    uint32_t color_formats[8], depth_format, stencil_format, sample_count;
    uint32_t local_size[3];
    const uint8_t *vs_varying_layout; size_t vs_varying_layout_size;
    NSArray *linked;            // id<MTLFunction> (MTLLinkedFunctions functions + privateFunctions)
    NSArray *preloaded;         // id<MTLDynamicLibrary> (descriptor preloadedLibraries for this stage)
    NSArray *archives;          // id<MTLBinaryArchive>
    BOOL fail_on_archive_miss;
    uint32_t compile_flags;     // PLJ110NMC_FLAG_* added to the compile (fragment: PLJ110NMC_FLAG_BLEND_DESCRIPTORS when a blend shader is needed)
    // Render-pass tile kernel seed/writeback (see PLJ110NmCompileRequest).
    uint32_t imageblock_seed_mask, imageblock_writeback_mask;
    uint32_t imageblock_extent[2], imageblock_layers;
    uint32_t imageblock_width, imageblock_height;
    id store_archive;           // PLJ110NMV2BinaryArchive: addXPipelineFunctionsWithDescriptor: stores the result there
} PLJ110NMV2StageRequest;
// nil + *error on failure (counted per shader name, see plj110nmv2_compiler_failures).
extern "C" PLJ110NMV2Shader *plj110nmv2_compile_stage(id device, const PLJ110NMV2StageRequest *req, NSError **error);
// Deferred compute-imageblock variant: compile+create for imageblock w x h, 0 on failure.
extern "C" uint64_t plj110nmv2_imageblock_variant(id device, id pipeline, NSUInteger w, NSUInteger h, NSUInteger tx, NSUInteger ty, NSString **why);
// Tile PSO variant for tile w x h, threadsPerTile tx x ty, pass extent pw x ph, layers.
// Returns compute pipeline handle; shaderOut (optional) receives the variant shader.
extern "C" uint64_t plj110nmv2_tile_variant(id device, id pipeline, NSUInteger w, NSUInteger h,
                                            NSUInteger tx, NSUInteger ty, NSUInteger pw, NSUInteger ph,
                                            NSUInteger layers, PLJ110NMV2Shader **shaderOut, NSString **why);
extern "C" NSData *plj110nmv2_compile_msl(id device, NSString *source, MTLCompileOptions *options, NSString **warnings, NSError **error);
extern "C" PLJ110NmCompiler *plj110nmv2_compiler(id device);
extern "C" PLJ110NmCache *plj110nmv2_compiler_cache(id device);
extern "C" void plj110nmv2_compiler_attach(id device);                  // creates compiler/cache, installs meta ops
extern "C" NSArray<NSString *> *plj110nmv2_compiler_failures(void);    // "name: count status detail"
extern "C" size_t plj110nmv2_compiler_status(char *out, size_t size);
extern "C" bool plj110nmv2_shader_info(const PLJ110NmReflection *r, PLJ110NmShaderInfo *out);   // false: exceeds PLJ110NmShaderInfo limits
extern "C" NSError *plj110nmv2_error(NSString *domain, NSInteger code, NSString *what);

// ---- library / function (PLJ110NMV2Library.mm)
@interface PLJ110NMV2Library : PLJ110NMV2Object <MTLLibrary> {
@public
    NSData *_metallib;          // MTLB bytes (immutable)
    uint64_t _libraryId;        // unique monotonic id for immutable _metallib
    NSArray<NSString *> *_names, *_externNames;
    NSDictionary<NSString *, NSNumber *> *_stages;   // name -> MTLFunctionType
    NSString *_installName;
}
@end

@interface PLJ110NMV2Function : PLJ110NMV2Object <MTLFunction> {
@public
    PLJ110NMV2Library *_library;
    NSString *_name;             // Original metallib entry for AIR and reflection.
    NSString *_specializedName;  // Optional exported symbol for a visible specialization.
    MTLFunctionType _functionType;
    std::vector<PLJ110NmFunctionConstant> _constants;   // specialization values (sorted by index)
    MTLFunctionOptions _options;
    NSDictionary *_constantsDictionary;             // lazily, MTLFunctionConstant subclasses
}
@end
extern "C" PLJ110NMV2Library *plj110nmv2_library_with_metallib(id device, NSData *metallib, NSError **error);
// ---- dynamic libraries (PLJ110NMV2FunctionTables.mm)
extern "C" MTLLibraryType plj110nmv2_library_type(id library);
extern "C" NSString *plj110nmv2_library_attach_options(id library, MTLCompileOptions *options);  // nil library: validate only
extern "C" void plj110nmv2_library_note_file(id library, NSString *path);  // nil path: trailer/file_type only
extern "C" bool plj110nmv2_dynamic_expand(id device, PLJ110NMV2Library *consumer, NSArray *preloaded,
                                          NSMutableArray *linked, NSString **why);
extern "C" size_t plj110nmv2_dynamic_status(char *out, size_t size);
// Reflection object graph (MTLArgument / MTLStructType / ... subclasses) of one function, from the AIR metadata.
extern "C" NSArray *plj110nmv2_function_arguments(PLJ110NMV2Function *fn, NSError **error);

// ---- pipelines (PLJ110NMV2Pipelines.mm)
@interface PLJ110NMV2RenderPipelineState : PLJ110NMV2Object <MTLRenderPipelineState> {
@public
    uint64_t _pipeline;
    PLJ110NMV2Shader *_vs, *_fs;
    MTLRenderPipelineDescriptor *_descriptor; // copy, for additional binary functions
    BOOL _supportICB;
    uint32_t _colorFormats[8], _depthFormat, _stencilFormat, _sampleCount, _imageblockSampleLength;
    // Tile PSO (MTLTileRenderPipelineDescriptor): compilation defers to first
    // dispatch, when tile dimensions / pass extent are known.
    BOOL _isTile;
    MTLTileRenderPipelineDescriptor *_tileDescriptor;
    NSMutableDictionary *_tileVariants; // key -> @[handle, shader]
    NSUInteger _tileMaxThreads;
    BOOL _tileThreadgroupMatches;
    NSUInteger _tileStaticThreadgroupMemory;
}
@end

@interface PLJ110NMV2ComputePipelineState : PLJ110NMV2Object <MTLComputePipelineState> {
@public
    uint64_t _pipeline;
    PLJ110NMV2Shader *_cs;
    MTLComputePipelineDescriptor *_descriptor; // copy, for additional binary functions
    NSUInteger _maxThreads, _executionWidth, _staticThreadgroupMemory;
    BOOL _supportICB;
    // Compute [[imageblock]] kernels: the scratch lowering needs the imageblock
    // width/height at compile time, but Metal only supplies them at encode time
    // (setImageblockWidth:height:). Creation therefore defers compilation and
    // the encoder compiles/binds a per-dimensions variant at first dispatch.
    BOOL _imageblockDeferred;
    MTLComputePipelineDescriptor *_imageblockDescriptor;
    NSMutableDictionary *_imageblockVariants; // "WxH" -> @[pipeline handle, shader]
    NSUInteger _imageblockStride;
}
@end

@interface PLJ110NMV2BinaryArchive : PLJ110NMV2Object <MTLBinaryArchive> {
@public
    PLJ110NmCache *_cache;          // private user dir (entries added here) + the archive file as a seed pack
    NSString *_dir;
    NSURL *_url;
    std::mutex _lock;
}
@end

// ---- states (PLJ110NMV2States.mm)
@interface PLJ110NMV2SamplerState : PLJ110NMV2Object <MTLSamplerState> {
@public
    uint64_t _handle;
    uint8_t _descriptor[32];
    uint64_t _resourceID;
    MTLSamplerDescriptor *_desc;
}
@end

@interface PLJ110NMV2DepthStencilState : PLJ110NMV2Object <MTLDepthStencilState> {
@public
    uint64_t _handle;
    MTLDepthStencilDescriptor *_desc;
}
@end

// Lazily created plj110nm texture view of an PLJ110NMV2Texture (key: pixel format; 0 = the texture's own).
// Returns 0 (and logs once) when the texture cannot be described. descriptor_out / resource_id may be NULL.
extern "C" uint64_t plj110nmv2_texture_view(id texture, MTLPixelFormat format, uint8_t descriptor_out[32], uint64_t *resource_id);
extern "C" MTLResourceID plj110nmv2_texture_gpu_resource_id(id texture);   // Tier-2 bindless id (descriptor heap index)

/* ---- OX: argument encoders, function tables, parallel/deferred encoders (Phase 6) ---- */
// Files: PLJ110NMV2ArgumentEncoder.mm, PLJ110NMV2FunctionTables.mm, PLJ110NMV2ParallelDeferred.mm; plain C++
// cores in PLJ110NMV2OXCore.h (host-tested by tools/tests/test_ox_host.cpp). Not compiled yet.

// Argument encoders (Tier 2, docs/binding-model.md). From reflection: a struct type whose members
// carry compiler offsets (MTLFunction newArgumentEncoderWithBufferIndex:, MTLBufferBinding);
// encodedLength 0 = derived from the members. From descriptors: newArgumentEncoderWithArguments:.
extern "C" id<MTLArgumentEncoder> plj110nmv2_argument_encoder_with_struct(id device, MTLStructType *type, NSUInteger encodedLength, NSUInteger alignment);
extern "C" id<MTLArgumentEncoder> plj110nmv2_argument_encoder_with_arguments(id device, NSArray<MTLArgumentDescriptor *> *arguments);
extern "C" id<MTLArgumentEncoder> plj110nmv2_argument_encoder_with_function(PLJ110NMV2Function *fn, NSUInteger bufferIndex);

// Function handles and visible function tables (pipeline states call these from
// functionHandleWithFunction:(stage:) / newVisibleFunctionTableWithDescriptor:(stage:)).
// shader: an explicit id when known (0: plj110nm_function_id of the function). Table entries
// are the handles' gpuResourceID values; the compiled dispatch loads the id from the table
// buffer and matches it against the MTLLinkedFunctions universe. The table object
// implements PLJ110NMV2FunctionTableBacking (its buffer).
extern "C" id<MTLFunctionHandle> plj110nmv2_function_handle(id device, id<MTLFunction> function, uint64_t shader);
extern "C" id<MTLVisibleFunctionTable> plj110nmv2_visible_function_table(id device, MTLVisibleFunctionTableDescriptor *descriptor);

// Parallel render encoder (command buffer hook). Each sub-encoder is an PLJ110NMV2RenderEncoder on a
// private child command buffer (its own recorder), wrapped by PLJ110NMV2DeferredRenderEncoder. At
// endEncoding the parent opens the real pass on the command buffer and asks the encoder owner to
// splice every child's pass body into it, in creation order, through
//     extern "C" bool plj110nmv2_cb_adopt_child(PLJ110NMV2CommandBuffer *parent, PLJ110NMV2CommandBuffer *child);
// (OE, PLJ110NMV2Encoders.mm: plj110nmv2::splice_pass_body + merge of keep / IOSurface roots / flags;
// false = refused). It is looked up at run time, so a tree without it links and the parallel
// encoder refuses honestly (nil, counted) instead.
extern "C" id plj110nmv2_cb_parallel_render_encoder(PLJ110NMV2CommandBuffer *cb, MTLRenderPassDescriptor *d);

// Counted refusals of the OX surfaces (one status line for the plugin report).
extern "C" void plj110nmv2_ox_refuse(const char *what);
extern "C" size_t plj110nmv2_ox_status(char *out, size_t size);

/* ---- KP: present (Phase 5; objc/PLJ110NMV2Present.mm, docs/present.md) ---- */
// mode: 0 presentDrawable, 1 presentDrawable:atTime:, 2 presentDrawable:afterMinimumDuration:.
// Records the present on the command buffer; path is chosen here (classify), refusals fail the buffer.
extern "C" void plj110nmv2_present_drawable(PLJ110NMV2CommandBuffer *cb, id<MTLDrawable> drawable, uint32_t mode, CFTimeInterval when);
// Called after the buffer's final submission is queued (fence = its commit token); queues the presents.
extern "C" void plj110nmv2_present_committed(PLJ110NMV2CommandBuffer *cb, PLJ110NmFenceToken fence);
// One status fragment for plj110nmv2_status (writes its own leading space).
extern "C" size_t plj110nmv2_present_status(char *out, size_t size);
// Records the drawable -> scan-out copy into the buffer (before commit). False: source not expressible; the buffer is not refused here.
extern "C" bool plj110nmv2_cb_resolve_to_scanout(PLJ110NMV2CommandBuffer *cb, id<MTLTexture> src, uint64_t scanout, uint32_t width, uint32_t height);
/* ---- end KP: present ---- */

/* ---- ICB: indirect command buffers (objc/PLJ110NMV2Indirect.mm, core PLJ110NMV2IndirectCore.h) ---- */
// CPU-encoded ICBs: each indirect command is materialized once into a command_batch
// fragment; execute splices the range's fragments into the executing pass. The
// disturbance masks name the encoder state the splice overwrote, so the encoder can
// restore its own pipeline/buffer/threadgroup-memory bindings afterwards (Metal:
// executeCommandsInBuffer: does not change encoder state). GPU-encoded ICBs
// (argument-buffer execution, GPU execution ranges) refuse honestly.
struct PLJ110NMV2ICBDisturbance {
    uint32_t vertex_mask, fragment_mask, kernel_mask, tgmem_mask;
    BOOL pipeline;
};
extern "C" bool plj110nmv2_icb_execute(PLJ110NMV2CommandBuffer *cb, PLJ110NMV2Recording *r, id icb,
                                       NSRange range, bool compute, PLJ110NMV2ICBDisturbance *disturb, NSString **why);
extern "C" bool plj110nmv2_icb_reset(id icb, NSRange range, NSString **why);
extern "C" bool plj110nmv2_icb_copy(id src, NSRange range, id dst, NSUInteger dstIndex, NSString **why);
extern "C" bool plj110nmv2_icb_optimize(id icb, NSRange range, NSString **why);
extern "C" size_t plj110nmv2_icb_status(char *out, size_t size);
