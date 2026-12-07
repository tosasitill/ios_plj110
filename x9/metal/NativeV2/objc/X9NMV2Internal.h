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
    NSMutableArray *_residencySets;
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
}
@end

@interface X9NMV2SurfaceRoot : NSObject {
@public
    id<MTLDevice> _device;
    IOSurfaceRef _surface;      // retained
    X9nmSurfaceImport _import;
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
