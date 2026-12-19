// SPDX-License-Identifier: MIT
// Exercise the production stack + synchronous handoff, without MTLCompiler or a device.
#include "PLJ110NMV2CompilerWorker.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

static void check_calls(PLJ110NMV2CompilerWorker *worker) {
    assert(!worker->run(nil));
    const pthread_t caller = pthread_self();
    __block pthread_t first = nullptr;
    __block NSString *result = nil;
    assert(worker->run(^{
        first = pthread_self();
        assert(!pthread_equal(first, caller));
        assert(pthread_get_stacksize_np(first) >= (16u << 20));
        assert(!worker->run(^{ assert(false); }));
        result = [NSString stringWithFormat:@"answer %u", 42u];
    }));
    assert([result isEqualToString:@"answer 42"]);

    // The worker must not keep closures (including their input buffers) alive while idle.
    __weak NSObject *weakInput;
    @autoreleasepool {
        NSObject *input = [NSObject new];
        weakInput = input;
        assert(worker->run(^{ assert(input && pthread_equal(first, pthread_self())); }));
    }
    assert(!weakInput);

    // Competing clients must get only their own result, on the same serial service.
    const pthread_t expected = first;
    constexpr unsigned clients = 8, rounds = 128;
    std::atomic<unsigned> busy{0}, count{0};
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < clients; ++i) {
        threads.emplace_back([&, i] {
            for (unsigned j = 0; j < rounds; ++j) {
                @autoreleasepool {
                    const unsigned request = i * rounds + j;
                    __block NSNumber *answer = nil;
                    auto *active = &busy, *calls = &count;
                    assert(worker->run(^{
                        assert(pthread_equal(expected, pthread_self()));
                        assert(active->fetch_add(1) == 0);
                        answer = @(request);
                        ++*calls;
                        assert(active->fetch_sub(1) == 1);
                    }));
                    assert(answer && answer.unsignedIntValue == request);
                }
            }
        });
    }
    for (auto &thread : threads) thread.join();
    assert(count == clients * rounds && !busy);
}

int main() {
    @autoreleasepool {
        PLJ110NMV2CompilerWorker unused;
        for (unsigned i = 0; i != 3; ++i) {
            PLJ110NMV2CompilerWorker worker;
            check_calls(&worker);
        }
    }
    puts("MSL compiler worker: stack, lifetime, recursion, serialization and shutdown OK");
}
