// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2, Phase 6 (owner OX): MTLParallelRenderCommandEncoder and the deferred render
// encoder it hands out.
//
// NativeMetal V2 uses its deferred render encoder only here: sub-encoders record, and the parallel
// encoder replays them into one real render pass at endEncoding, in creation order. Ported to the
// recorder model (contract section 1):
//  - parallelRenderCommandEncoderWithDescriptor: opens the real pass on the command buffer at once
//    (an PLJ110NMV2RenderEncoder, BEGIN_RENDER_PASS recorded), so the command buffer sees an open encoder:
//    other encoders and a commit before endEncoding are refused by the encoder owner, as Metal requires;
//  - every renderCommandEncoder is an PLJ110NMV2RenderEncoder on its own private child command buffer
//    (own PLJ110NmRecorder: sub-encoders on different threads never share state), wrapped by
//    PLJ110NMV2DeferredRenderEncoder, which forwards every MTLRenderCommandEncoder message to it;
//  - endEncoding requires every sub-encoder to have ended, then splices each child's pass body
//    (without its own BEGIN/END) into the real pass in creation order through the encoder owner's
//    plj110nmv2_cb_adopt_child (plj110nmv2::splice_pass_body + keep-alive / IOSurface root merge), and ends
//    the real pass. Store actions set on the parallel encoder patch the real BEGIN payload.
// A malformed child recording refuses the whole command buffer (never a partial pass).
// Not compiled yet: no iOS SDK on the Linux host.

#import "PLJ110NMV2Internal.h"
#include <dlfcn.h>

@interface PLJ110NMV2CommandBuffer (PLJ110NMV2OXChild)
- (instancetype)initWithQueue:(PLJ110NMV2CommandQueue *)queue retained:(BOOL)retained;
@end

typedef bool (*PLJ110NMV2AdoptChildFn)(PLJ110NMV2CommandBuffer *parent, PLJ110NMV2CommandBuffer *child);

// Looked up at run time (see PLJ110NMV2Internal.h, OX section): a tree whose encoder owner has not
// provided it links, and parallel encoders are refused honestly.
static PLJ110NMV2AdoptChildFn plj110nmv2_adopt_child_fn(void) {
    static PLJ110NMV2AdoptChildFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        fn = (PLJ110NMV2AdoptChildFn)dlsym(RTLD_SELF, "plj110nmv2_cb_adopt_child");
        if (!fn) plj110nmv2_log("parallel render encoders refused: plj110nmv2_cb_adopt_child is not in this build");
    });
    return fn;
}

static std::atomic<uint64_t> g_ox_parallel{0}, g_ox_sub_encoders{0};

// ---------------------------------------------------------------------------------------------
// Deferred render encoder: records into its child command buffer's recorder now, replayed (spliced)
// by the parallel encoder later.

@interface PLJ110NMV2DeferredRenderEncoder : NSObject <MTLRenderCommandEncoder> {
@public
    id<MTLDevice> _device;
    PLJ110NMV2CommandBuffer *_child;            // private, never committed; kept alive by the parent cb
    id<MTLRenderCommandEncoder> _inner;     // PLJ110NMV2RenderEncoder recording into _child
    std::atomic<bool> _ended;
    NSUInteger _ordinal;                    // creation order within the parallel encoder
}
@end

@implementation PLJ110NMV2DeferredRenderEncoder
- (id)forwardingTargetForSelector:(SEL)sel { return _inner; }
- (BOOL)respondsToSelector:(SEL)sel { return [super respondsToSelector:sel] || [(id)_inner respondsToSelector:sel]; }
- (BOOL)conformsToProtocol:(Protocol *)p { return [super conformsToProtocol:p] || [(id)_inner conformsToProtocol:p]; }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
    return [super methodSignatureForSelector:sel] ?: [(NSObject *)_inner methodSignatureForSelector:sel];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _inner.label; }
- (void)setLabel:(NSString *)label { _inner.label = label; }
- (void)endEncoding {
    bool was = false;
    if (!_ended.compare_exchange_strong(was, true)) return;
    [_inner endEncoding];
}
- (NSString *)description {
    return [NSString stringWithFormat:@"<PLJ110NMV2DeferredRenderEncoder %p #%lu ended=%d inner=%@>", self, (unsigned long)_ordinal, (int)_ended.load(), _inner];
}
@end

// ---------------------------------------------------------------------------------------------
// Parallel render encoder.

@interface PLJ110NMV2ParallelRenderEncoder : NSObject <MTLParallelRenderCommandEncoder> {
@public
    id<MTLDevice> _device;
    PLJ110NMV2CommandBuffer *_cb;
    MTLRenderPassDescriptor *_desc;          // copy; sub-encoders get it for their (dropped) BEGIN
    id<MTLRenderCommandEncoder> _real;       // the pass on the command buffer
    NSMutableArray<PLJ110NMV2DeferredRenderEncoder *> *_subs;
    NSMutableArray<NSString *> *_debugGroups;
    NSString *_label;
    std::mutex _lock;
    BOOL _ended;
}
@end

@implementation PLJ110NMV2ParallelRenderEncoder
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { std::lock_guard<std::mutex> g(_lock); return _label; }
- (void)setLabel:(NSString *)label { std::lock_guard<std::mutex> g(_lock); _label = [label copy]; _real.label = label; }

- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    std::lock_guard<std::mutex> g(_lock);
    if (_ended) { plj110nmv2_cb_refuse(_cb, @"renderCommandEncoder after the parallel encoder ended"); return nil; }
    PLJ110NMV2CommandBuffer *child = [[PLJ110NMV2CommandBuffer alloc] initWithQueue:_cb->_queue retained:_cb->_retainedReferences];
    if (!child) { plj110nmv2_cb_refuse(_cb, @"parallel render: child command buffer could not be created"); return nil; }
    id<MTLRenderCommandEncoder> inner = plj110nmv2_cb_render_encoder(child, _desc);
    if (!inner) { plj110nmv2_cb_refuse(_cb, @"parallel render: sub-encoder could not be created"); return nil; }
    PLJ110NMV2DeferredRenderEncoder *sub = [PLJ110NMV2DeferredRenderEncoder new];
    sub->_device = _device;
    sub->_child = child;
    sub->_inner = inner;
    sub->_ordinal = _subs.count;
    [_subs addObject:sub];
    plj110nmv2_cb_keep(_cb, child);   // keep the child through the parent’s completion handlers
    ++g_ox_sub_encoders;
    return sub;
}

// Store actions of the whole parallel pass: patched into the real BEGIN_RENDER_PASS payload.
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real setColorStoreAction:a atIndex:i]; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)i { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real setColorStoreActionOptions:o atIndex:i]; }
- (void)setDepthStoreAction:(MTLStoreAction)a { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real setDepthStoreAction:a]; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real setDepthStoreActionOptions:o]; }
- (void)setStencilStoreAction:(MTLStoreAction)a { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real setStencilStoreAction:a]; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real setStencilStoreActionOptions:o]; }

// Debug groups / signposts of the parallel encoder: forwarded to the real pass's encoder.
- (void)insertDebugSignpost:(NSString *)s { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real insertDebugSignpost:s]; }
- (void)pushDebugGroup:(NSString *)s { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real pushDebugGroup:s]; }
- (void)popDebugGroup { std::lock_guard<std::mutex> g(_lock); if (!_ended) [_real popDebugGroup]; }

- (void)endEncoding {
    NSArray<PLJ110NMV2DeferredRenderEncoder *> *subs;
    {
        std::lock_guard<std::mutex> g(_lock);
        if (_ended) return;
        _ended = YES;
        subs = [_subs copy];
        [_subs removeAllObjects];
    }
    PLJ110NMV2AdoptChildFn adopt = plj110nmv2_adopt_child_fn();
    for (PLJ110NMV2DeferredRenderEncoder *sub in subs) {
        if (!sub->_ended.load()) {
            plj110nmv2_cb_refuse(_cb, [NSString stringWithFormat:@"parallel render: sub-encoder #%lu not ended before the parallel encoder", (unsigned long)sub->_ordinal]);
            break;
        }
        if (!adopt || !adopt(_cb, sub->_child)) {
            plj110nmv2_cb_refuse(_cb, [NSString stringWithFormat:@"parallel render: sub-encoder #%lu could not be spliced", (unsigned long)sub->_ordinal]);
            break;
        }
    }
    [_real endEncoding];
    ++g_ox_parallel;
}
- (void)dealloc {
    // Not ended: the real pass stays open, so the commit is refused by the encoder owner
    // ("commit while an encoder is still open"), never submitted without the sub-encoders' work.
    if (!_ended) plj110nmv2_log("parallel render encoder released without endEncoding (%lu sub-encoders)", (unsigned long)_subs.count);
}
@end

extern "C" id plj110nmv2_cb_parallel_render_encoder(PLJ110NMV2CommandBuffer *cb, MTLRenderPassDescriptor *d) {
    if (!plj110nmv2_adopt_child_fn()) {
        plj110nmv2_ox_refuse("parallel render encoder: the encoder owner provides no child splice");
        return nil;
    }
    if (!d) { plj110nmv2_ox_refuse("parallel render encoder: nil descriptor"); return nil; }
    PLJ110NMV2ParallelRenderEncoder *p = [PLJ110NMV2ParallelRenderEncoder new];
    p->_device = cb->_device;
    p->_cb = cb;
    p->_desc = [d copy];
    p->_subs = [NSMutableArray array];
    p->_real = plj110nmv2_cb_render_encoder(cb, p->_desc);
    if (!p->_real) { plj110nmv2_ox_refuse("parallel render encoder: the pass could not be opened"); return nil; }
    return p;
}
