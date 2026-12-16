// SPDX-License-Identifier: MIT
#pragma once

#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <mutex>
#include <pthread.h>

// One synchronous service, one reusable stack. A dispatch worker's 512 KiB
// stack is too small for recursive MSL compilation. Start only on a cache miss;
// never overlap requests or leave a request block retained while idle.
class X9NMV2CompilerWorker {
    std::mutex serial;
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    pthread_t thread = nullptr;
    void (^job)(void) = nil;
    static inline thread_local bool compiling = false;

    static void *loop(void *ctx) {
        auto *worker = static_cast<X9NMV2CompilerWorker *>(ctx);
        compiling = true;
        for (;;) {
            dispatch_semaphore_wait(worker->ready, DISPATCH_TIME_FOREVER);
            if (!worker->job) return nullptr;
            @autoreleasepool { worker->job(); }
            dispatch_semaphore_signal(worker->done);
        }
    }

    bool start() {
        pthread_attr_t attr;
        pthread_t created;
        if (pthread_attr_init(&attr)) return false;
        bool ok = !pthread_attr_setstacksize(&attr, 16u << 20) &&
                  !pthread_create(&created, &attr, loop, this);
        pthread_attr_destroy(&attr);
        if (ok) thread = created; // a failed creation can be retried next time
        return ok;
    }

public:
    bool run(void (^body)(void)) {
        if (!body || compiling) return false; // do not deadlock on recursive service entry
        std::lock_guard<std::mutex> guard(serial);
        if (!thread && !start()) return false;
        job = body;
        dispatch_semaphore_signal(ready);
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        job = nil;
        return true;
    }

    ~X9NMV2CompilerWorker() {
        std::lock_guard<std::mutex> guard(serial);
        if (!thread) return;
        dispatch_semaphore_signal(ready); // nil job: exit before releasing the semaphores
        pthread_join(thread, nullptr);
    }
};
