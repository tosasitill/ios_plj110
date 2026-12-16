// SPDX-License-Identifier: MIT
// Recording and completion ownership shared by the encoders and the command buffer.
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "x9nm_record.h"

// Caller holds the command lock. No arrays for command buffers with no handlers.
// A writeback can be the first (or only) callback; allocate on that path too.
static inline void x9nmv2_add_handler(NSMutableArray<MTLCommandBufferHandler> *__strong &handlers,
                                     MTLCommandBufferHandler block, bool writeback = false) {
    if (!handlers) handlers = [NSMutableArray array];
    if (writeback) [handlers insertObject:[block copy] atIndex:0];
    else [handlers addObject:[block copy]];
}

struct X9NMV2Recording {
    X9nmRecorder rec;
    uint32_t flags = 0;
    __weak id openEncoder;
    NSMutableSet *keep = [NSMutableSet set];           // objects whose GPU handles the recording names
    NSHashTable *roots = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    NSHashTable *writtenRoots = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    const void *kept_fast[64] = {};
    uint64_t used_tokens[64] = {};
    X9NMV2Recording() { x9nm_rec_init(&rec); }
    ~X9NMV2Recording() { x9nm_rec_free(&rec); }
};

// A wait can fail while the GPU still owns the resources. A confirmed fault
// leaves storage quarantine to Rust; a timeout/lost token is not retirement.
static inline bool x9nmv2_terminal_wait(int32_t result, uint32_t status) {
    return result == X9NM_OK || (result == X9NM_ERR_FAULT && status == X9NM_FENCE_STATUS_ERROR);
}

// Status is published before callbacks. Only the callback thread itself may
// skip its own wait; other waiters must see writebacks and retirement first.
static inline const void *&x9nmv2_active_completion() {
    static thread_local const void *current = nullptr;
    return current;
}

static inline void x9nmv2_finish_handlers(id<MTLCommandBuffer> cb, X9NMV2Recording *r,
    NSMutableArray<MTLCommandBufferHandler> *scheduled, NSMutableArray<MTLCommandBufferHandler> *completed,
    dispatch_semaphore_t done, bool terminal) {
    const void *previous = x9nmv2_active_completion();
    x9nmv2_active_completion() = (__bridge const void *)cb;
    for (MTLCommandBufferHandler h in scheduled) h(cb);
    for (MTLCommandBufferHandler h in completed) h(cb);
    [scheduled removeAllObjects];
    [completed removeAllObjects];
    if (terminal && r && !r->openEncoder) {
        // No command-buffer lock here: releases may invoke client deallocators.
        // Ended encoders can outlive the command. Keep their recorder address
        // stable; clear only the recording's ownership of referenced objects.
        [r->writtenRoots removeAllObjects];
        [r->roots removeAllObjects];
        [r->keep removeAllObjects];
        memset(r->kept_fast, 0, sizeof r->kept_fast);
        memset(r->used_tokens, 0, sizeof r->used_tokens);
    }
    x9nmv2_active_completion() = previous;
    dispatch_semaphore_signal(done);
}

static inline void x9nmv2_wait_for_handlers(id<MTLCommandBuffer> cb, dispatch_semaphore_t done) {
    if (x9nmv2_active_completion() == (__bridge const void *)cb) return;
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    dispatch_semaphore_signal(done);
}
