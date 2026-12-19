// SPDX-License-Identifier: MIT
#pragma once

#import <Foundation/Foundation.h>
#include <atomic>
#include <dispatch/dispatch.h>
#include <mutex>
#include <pthread.h>

// Synchronous compiler service on reusable 16 MiB stacks (a dispatch worker's
// 512 KiB stack is too small for recursive MSL compilation). Workers start only
// on a cache miss; a worker never overlaps requests or keeps a request block
// retained while idle. The pool runs up to kWorkers compilations in parallel:
// each worker thread owns its MTLCompiler service (created thread-locally by
// the caller), so no service object is shared across threads.
class PLJ110NMV2CompilerWorker {
    std::mutex serial;
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    pthread_t thread = nullptr;
    void (^job)(void) = nil;
    static inline thread_local bool compiling = false;

    static void *loop(void *ctx) {
        auto *worker = static_cast<PLJ110NMV2CompilerWorker *>(ctx);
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

    // Caller holds `serial`.
    bool run_locked(void (^body)(void)) {
        if (!thread && !start()) return false;
        job = body;
        dispatch_semaphore_signal(ready);
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        job = nil;
        return true;
    }

public:
    static bool compiling_on_this_thread() { return compiling; }

    bool run(void (^body)(void)) {
        if (!body || compiling) return false; // do not deadlock on recursive service entry
        std::lock_guard<std::mutex> guard(serial);
        return run_locked(body);
    }

    // 1 = ran, 0 = busy (another request owns this worker), -1 = could not run.
    int try_run(void (^body)(void)) {
        if (!body || compiling) return -1;
        std::unique_lock<std::mutex> guard(serial, std::try_to_lock);
        if (!guard.owns_lock()) return 0;
        return run_locked(body) ? 1 : -1;
    }

    ~PLJ110NMV2CompilerWorker() {
        std::lock_guard<std::mutex> guard(serial);
        if (!thread) return;
        dispatch_semaphore_signal(ready); // nil job: exit before releasing the semaphores
        pthread_join(thread, nullptr);
    }
};

class PLJ110NMV2CompilerPool {
public:
    static constexpr unsigned kWorkers = 4;

private:
    PLJ110NMV2CompilerWorker workers[kWorkers];
    std::atomic<unsigned> next{0};

public:
    // Prefer an idle worker (round-robin start so concurrent cache misses spread
    // across stacks); block on the first-choice worker only when all are busy.
    bool run(void (^body)(void)) {
        if (!body || PLJ110NMV2CompilerWorker::compiling_on_this_thread()) return false;
        const unsigned first = next.fetch_add(1, std::memory_order_relaxed) % kWorkers;
        for (unsigned i = 0; i < kWorkers; ++i) {
            int r = workers[(first + i) % kWorkers].try_run(body);
            if (r > 0) return true;
            if (r < 0) return false; // start failure / recursion: do not queue behind others
        }
        return workers[first].run(body);
    }
};
