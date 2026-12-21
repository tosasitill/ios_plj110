// SPDX-License-Identifier: MIT
// Recording and completion ownership shared by the encoders and the command buffer.
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "plj110nm_record.h"
#include <algorithm>
#include <pthread.h>
#include <utility>
#include <vector>

// Optional cache-scope release hook (provided by PLJ110NMV2Backend.mm; weak_import so host tests link without IOKit).
extern "C" bool plj110nmv2_cache_scope(uint32_t operation, uint64_t address, uint64_t bytes) __attribute__((weak_import));

// Caller holds the command lock. No arrays for command buffers with no handlers.
// A writeback can be the first (or only) callback; allocate on that path too.
static inline void plj110nmv2_add_handler(NSMutableArray<MTLCommandBufferHandler> *__strong &handlers,
                                     MTLCommandBufferHandler block, bool writeback = false) {
    if (!handlers) handlers = [NSMutableArray array];
    if (writeback) [handlers insertObject:[block copy] atIndex:0];
    else [handlers addObject:[block copy]];
}

struct PLJ110NMV2Recording {
    PLJ110NmRecorder rec;
    uint32_t flags = 0;
    __weak id openEncoder;
    pthread_t openEncoderOwner{};   // thread that began openEncoder (commit wait, f00ab65)
    bool openEncoderOwnerValid = false;
    NSMutableSet *keep = [NSMutableSet set];           // objects whose GPU handles the recording names
    NSHashTable *roots = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    NSHashTable *writtenRoots = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    std::vector<std::pair<uint64_t, uint64_t>> scopeRanges; // {base, bytes} acquired in PLJ110RenderScope
    bool scopeHoldAll = false;                              // PLJ110ScopeHoldAll acquired for this command buffer
    const void *kept_fast[64] = {};
    uint64_t used_tokens[64] = {};
    PLJ110NMV2Recording() { plj110nm_rec_init(&rec); }
    ~PLJ110NMV2Recording() { plj110nm_rec_free(&rec); }
};

static inline void plj110nmv2_scope_release(PLJ110NMV2Recording *r) {
    if (!r || !plj110nmv2_cache_scope) return;
    for (const auto &p : r->scopeRanges) plj110nmv2_cache_scope(4u, p.first, p.second); // kPLJ110ScopeRelease
    r->scopeRanges.clear();
    if (r->scopeHoldAll) {
        r->scopeHoldAll = false;
        plj110nmv2_cache_scope(6u, 0, 0); // kPLJ110ScopeReleaseAll
    }
}

// A wait can fail while the GPU still owns the resources. A confirmed fault
// leaves storage quarantine to Rust; a timeout/lost token is not retirement.
static inline bool plj110nmv2_terminal_wait(int32_t result, uint32_t status) {
    return result == PLJ110NM_OK || (result == PLJ110NM_ERR_FAULT && status == PLJ110NM_FENCE_STATUS_ERROR);
}

// Status is published before callbacks. Only the callback thread itself may
// skip its own wait; other waiters must see writebacks and retirement first.
static inline const void *&plj110nmv2_active_completion() {
    static thread_local const void *current = nullptr;
    return current;
}

static inline void plj110nmv2_finish_handlers(id<MTLCommandBuffer> cb, PLJ110NMV2Recording *r,
    NSMutableArray<MTLCommandBufferHandler> *scheduled, NSMutableArray<MTLCommandBufferHandler> *completed,
    dispatch_semaphore_t done, bool terminal) {
    const void *previous = plj110nmv2_active_completion();
    plj110nmv2_active_completion() = (__bridge const void *)cb;
    for (MTLCommandBufferHandler h in scheduled) h(cb);
    for (MTLCommandBufferHandler h in completed) h(cb);
    [scheduled removeAllObjects];
    [completed removeAllObjects];
    if (terminal && r && !r->openEncoder) {
        plj110nmv2_scope_release(r);
        // No command-buffer lock here: releases may invoke client deallocators.
        // Ended encoders can outlive the command. Keep their recorder address
        // stable; clear only the recording's ownership of referenced objects.
        [r->writtenRoots removeAllObjects];
        [r->roots removeAllObjects];
        [r->keep removeAllObjects];
        memset(r->kept_fast, 0, sizeof r->kept_fast);
        memset(r->used_tokens, 0, sizeof r->used_tokens);
    }
    plj110nmv2_active_completion() = previous;
    dispatch_semaphore_signal(done);
}

static inline void plj110nmv2_wait_for_handlers(id<MTLCommandBuffer> cb, dispatch_semaphore_t done) {
    if (plj110nmv2_active_completion() == (__bridge const void *)cb) return;
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    dispatch_semaphore_signal(done);
}
