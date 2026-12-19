// SPDX-License-Identifier: MIT
// ARC host test: real recorder, handler dispatch and wait path, no device or GPU.
#import "PLJ110NMV2Completion.h"
#include <cassert>
#include <cstdio>

// Keep the command object alive independently of the texture and its root.
@interface HostCommand : NSObject {
@public
    PLJ110NMV2Recording recording;
    NSMutableArray<MTLCommandBufferHandler> *scheduled;
    NSMutableArray<MTLCommandBufferHandler> *completed;
    dispatch_semaphore_t done;
}
@end
@implementation HostCommand
- (instancetype)init {
    if ((self = [super init])) {
        done = dispatch_semaphore_create(0);
    }
    return self;
}
- (MTLCommandBufferStatus)status { return MTLCommandBufferStatusCompleted; }
- (void)finish:(BOOL)terminal {
    plj110nmv2_finish_handlers((id<MTLCommandBuffer>)self, &recording, scheduled, completed, done, terminal);
}
- (void)waitUntilCompleted {
    plj110nmv2_wait_for_handlers((id<MTLCommandBuffer>)self, done);
}
@end

static void check_lifetime() {
    HostCommand *cb = [HostCommand new];
    __weak NSObject *texture;
    __weak NSObject *surface;
    __block int sequence = 0;
    @autoreleasepool {
        NSObject *t = [NSObject new], *s = [NSObject new];
        texture = t;
        surface = s;
        [cb->recording.keep addObject:t];
        [cb->recording.roots addObject:s];
        [cb->recording.writtenRoots addObject:s];
        plj110nmv2_add_handler(cb->scheduled, ^(id<MTLCommandBuffer> b) {
            assert(b && texture && surface && ++sequence == 1);
        });
        plj110nmv2_add_handler(cb->completed, ^(id<MTLCommandBuffer> b) {
            assert(b && texture && surface && ++sequence == 3);
        });
        plj110nmv2_add_handler(cb->completed, ^(id<MTLCommandBuffer> b) {
            assert(texture && surface && ++sequence == 2); // IOSurface writeback first
            [b waitUntilCompleted]; // existing reentrant check must not deadlock
        }, true);
    }
    @autoreleasepool {
        assert(texture && surface);
        [cb finish:YES];
        [cb waitUntilCompleted];
    }
    assert(sequence == 3);
    assert(!texture && !surface);
    assert(cb->recording.keep.count == 0 && cb->recording.roots.count == 0 && cb->recording.writtenRoots.count == 0);
}

static void check_lazy_callbacks() {
    HostCommand *empty = [HostCommand new];
    assert(!empty->scheduled && !empty->completed);
    [empty finish:YES];
    [empty waitUntilCompleted];
    assert(!empty->scheduled && !empty->completed);
    HostCommand *onlyWriteback = [HostCommand new];
    __block unsigned calls = 0;
    plj110nmv2_add_handler(onlyWriteback->completed, ^(id<MTLCommandBuffer> b) {
        assert(b.status == MTLCommandBufferStatusCompleted);
        ++calls;
    }, true);
    assert(!onlyWriteback->scheduled && onlyWriteback->completed.count == 1);
    [onlyWriteback finish:YES];
    [onlyWriteback waitUntilCompleted];
    assert(calls == 1);
}

static void check_owners() {
    HostCommand *a = [HostCommand new], *b = [HostCommand new];
    __weak NSObject *shared;
    __weak NSObject *external;
    NSObject *owner = [NSObject new];
    external = owner;
    @autoreleasepool {
        NSObject *t = [NSObject new];
        shared = t;
        [a->recording.keep addObject:t];
        [b->recording.keep addObject:t];
        [b->recording.keep addObject:owner];
    }
    @autoreleasepool {
        [a finish:YES];
        assert(shared && external);
        [b finish:YES];
    }
    @autoreleasepool { assert(!shared && external && owner == external); }
    owner = nil;
    assert(!external && a->recording.keep.count == 0 && b->recording.keep.count == 0);
}

static void check_faults() {
    assert(plj110nmv2_terminal_wait(PLJ110NM_OK, PLJ110NM_FENCE_STATUS_PENDING));
    assert(plj110nmv2_terminal_wait(PLJ110NM_ERR_FAULT, PLJ110NM_FENCE_STATUS_ERROR));
    assert(!plj110nmv2_terminal_wait(PLJ110NM_ERR_FAULT, PLJ110NM_FENCE_STATUS_PENDING));
    assert(!plj110nmv2_terminal_wait(PLJ110NM_ERR_TIMEOUT, PLJ110NM_FENCE_STATUS_ERROR));
    assert(!plj110nmv2_terminal_wait(PLJ110NM_ERR_LOST, PLJ110NM_FENCE_STATUS_LOST));
    assert(!plj110nmv2_terminal_wait(PLJ110NM_ERR_BACKEND, PLJ110NM_FENCE_STATUS_ERROR));
    for (int fault = 0; fault < 2; ++fault) {
        HostCommand *cb = [HostCommand new];
        __weak NSObject *resource;
        @autoreleasepool {
            NSObject *t = [NSObject new];
            resource = t;
            [cb->recording.keep addObject:t];
        }
        @autoreleasepool {
            plj110nmv2_add_handler(cb->completed, ^(id<MTLCommandBuffer> b) { assert(b && resource); });
            [cb finish:plj110nmv2_terminal_wait(fault ? PLJ110NM_ERR_FAULT : PLJ110NM_ERR_TIMEOUT, PLJ110NM_FENCE_STATUS_ERROR)];
            [cb waitUntilCompleted];
        }
        assert((resource == nil) == (fault != 0));
        assert(cb->recording.keep.count == (fault ? 0 : 1));
    }
}

static void check_repeated_retained_commands() {
    NSMutableArray<HostCommand *> *history = [NSMutableArray array];
    for (unsigned i = 0; i != 64; ++i) {
        HostCommand *cb = [HostCommand new];
        [history addObject:cb];
        __weak NSObject *texture;
        @autoreleasepool {
            NSObject *t = [NSObject new];
            texture = t;
            [cb->recording.keep addObject:t];
        }
        [cb finish:YES];
        [cb waitUntilCompleted];
        assert(!texture);
    }
    assert(history.count == 64);

    HostCommand *open = [HostCommand new];
    NSObject *encoder = [NSObject new];
    open->recording.openEncoder = encoder;
    [open->recording.keep addObject:[NSObject new]];
    [open finish:YES];
    assert(open->recording.openEncoder == encoder && open->recording.keep.count == 1);
}

static void check_waiters() {
    HostCommand *cb = [HostCommand new];
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t resume = dispatch_semaphore_create(0);
    dispatch_semaphore_t started = dispatch_semaphore_create(0);
    dispatch_semaphore_t returned = dispatch_semaphore_create(0);
    [cb->recording.keep addObject:[NSObject new]];
    dispatch_group_t readers = dispatch_group_create();
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    plj110nmv2_add_handler(cb->completed, ^(id<MTLCommandBuffer> b) {
        assert(b);
        dispatch_semaphore_signal(entered);
        dispatch_semaphore_wait(resume, DISPATCH_TIME_FOREVER);
    });
    dispatch_async(q, ^{ [cb finish:YES]; });
    dispatch_semaphore_wait(entered, DISPATCH_TIME_FOREVER);
    for (unsigned i = 0; i != 3; ++i) {
        dispatch_group_async(readers, q, ^{
            dispatch_semaphore_signal(started);
            [cb waitUntilCompleted];
            assert(cb->recording.keep.count == 0);
            dispatch_semaphore_signal(returned);
        });
    }
    for (unsigned i = 0; i != 3; ++i) dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
    assert(dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC)) != 0);
    dispatch_semaphore_signal(resume);
    assert(dispatch_group_wait(readers, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
}

int main(int argc, char **) {
    @autoreleasepool {
        if (argc == 1) {
            check_lifetime();
            check_lazy_callbacks();
            check_owners();
            check_faults();
            check_repeated_retained_commands();
        }
        check_waiters();
    }
    puts("recorder lifetime and completion waits: OK");
}
