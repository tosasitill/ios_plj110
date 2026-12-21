// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2: MTLCounterSampleBuffer / GPU counters.
//
// One counter set is real on this hardware: MTLCommonCounterSetTimestamp. A sample is the
// Mali CSF STORE_STATE TIMESTAMP instruction (planner: WRITE_TIMESTAMP opcode), which writes
// the GPU system timestamp -- the arch timer (cntvct) at the caps timestamp_frequency
// (26 MHz on MT6993) -- as one u64 into the sample buffer's backing MTLBuffer. No CPU clock
// is substituted and no value is synthesized: an unsampled slot keeps the
// MTLCounterErrorValue prefill, exactly as Metal specifies for a failed sample.
//
// The backing slots hold raw ticks. Metal's MTLCounterResultTimestamp is nanoseconds, so
// resolve converts ticks * 1e9 / timestamp_frequency (exact 128-bit arithmetic): on the CPU
// in resolveCounterRange (shared storage), and for a blit resolveCounters into a
// CPU-visible destination in a completion handler registered at encode time. A blit resolve
// into a private destination copies the raw ticks (there is no GPU-side scaling instruction
// in CSF and no meta shader for it yet); that limitation is logged, not hidden.
//
// StageUtilization / Statistic counter sets would need Mali hardware performance counters,
// which no kernel interface here exposes; they are not advertised. Tile-dispatch sampling
// points are not supported (no tile shading); stage, draw, dispatch and blit boundaries are.
#import "PLJ110NMV2Internal.h"
#include <mach/mach_time.h>
#include <string.h>

static uint64_t plj110nmv2_counter_frequency(id device) {
    PLJ110NMV2State *st = plj110nmv2_state(device);
    return st ? st->_info.timestamp_frequency : 0;
}

extern "C" uint64_t plj110nmv2_counter_ticks_to_ns(id device, uint64_t ticks) {
    if (ticks == MTLCounterErrorValue) return ticks;
    uint64_t freq = plj110nmv2_counter_frequency(device);
    if (!freq || freq == 1000000000ull) return ticks;
    unsigned __int128 ns = (unsigned __int128)ticks * 1000000000ull / freq;
    // Saturate below the error sentinel so a real sample never reads as a failed one.
    return ns >= MTLCounterErrorValue ? MTLCounterErrorValue - 1 : (uint64_t)ns;
}

extern "C" void plj110nmv2_counter_convert_in_place(id device, uint64_t *values, NSUInteger count) {
    uint64_t freq = plj110nmv2_counter_frequency(device);
    if (!values || !freq || freq == 1000000000ull) return;
    for (NSUInteger i = 0; i < count; ++i) values[i] = plj110nmv2_counter_ticks_to_ns(device, values[i]);
}

@interface PLJ110NMV2Counter : NSObject <MTLCounter>
@end
@implementation PLJ110NMV2Counter
- (NSString *)name { return MTLCommonCounterTimestamp; }
@end

@interface PLJ110NMV2CounterSet : NSObject <MTLCounterSet>
@end
@implementation PLJ110NMV2CounterSet
- (NSString *)name { return MTLCommonCounterSetTimestamp; }
- (NSArray<id<MTLCounter>> *)counters { return @[[PLJ110NMV2Counter new]]; }
@end

@implementation PLJ110NMV2CounterSampleBuffer
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)sampleCount { return _sampleCount; }
- (NSData *)resolveCounterRange:(NSRange)range {
    // Metal: CPU resolve only for shared storage, after the sampling command buffer
    // completed (the caller's contract, as on Apple GPUs).
    if (_storageMode != MTLStorageModeShared) return nil;
    if (range.location > _sampleCount || range.length > _sampleCount - range.location) return nil;
    const uint64_t *src = (const uint64_t *)_backing.contents;
    if (!src && range.length) return nil;
    NSMutableData *data = [NSMutableData dataWithLength:range.length * sizeof(uint64_t)];
    uint64_t *dst = (uint64_t *)data.mutableBytes;
    for (NSUInteger i = 0; i < range.length; ++i) dst[i] = plj110nmv2_counter_ticks_to_ns(_device, src[range.location + i]);
    return data;
}
@end

extern "C" id<MTLBuffer> plj110nmv2_counter_backing(id sampleBuffer, NSUInteger *sampleCount) {
    if (![sampleBuffer isKindOfClass:[PLJ110NMV2CounterSampleBuffer class]]) return nil;
    PLJ110NMV2CounterSampleBuffer *b = (PLJ110NMV2CounterSampleBuffer *)sampleBuffer;
    if (sampleCount) *sampleCount = b->_sampleCount;
    return b->_backing;
}

@implementation PLJ110NMV2DeviceMethods (Counters)
- (NSArray<id<MTLCounterSet>> *)counterSets {
    return plj110nmv2_counter_frequency(self) ? @[[PLJ110NMV2CounterSet new]] : @[];
}
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)point {
    if (!plj110nmv2_counter_frequency(self)) return NO;
    switch (point) {
    case MTLCounterSamplingPointAtStageBoundary:
    case MTLCounterSamplingPointAtDrawBoundary:
    case MTLCounterSamplingPointAtDispatchBoundary:
    case MTLCounterSamplingPointAtBlitBoundary:
        return YES;
    default:
        return NO;   // AtTileDispatchBoundary: no tile shading on this backend
    }
}
- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)descriptor error:(NSError **)error {
    auto fail = [&](MTLCounterSampleBufferError code, NSString *what) -> id<MTLCounterSampleBuffer> {
        if (error) *error = [NSError errorWithDomain:MTLCounterErrorDomain code:code userInfo:@{NSLocalizedDescriptionKey: what}];
        return nil;
    };
    if (!plj110nmv2_counter_frequency(self))
        return fail(MTLCounterSampleBufferErrorInvalid, @"GPU timestamp counter is not available");
    if (!descriptor || ![descriptor.counterSet.name isEqualToString:MTLCommonCounterSetTimestamp])
        return fail(MTLCounterSampleBufferErrorInvalid, @"only the timestamp counter set is supported");
    if (descriptor.storageMode != MTLStorageModeShared && descriptor.storageMode != MTLStorageModePrivate)
        return fail(MTLCounterSampleBufferErrorInvalid, @"counter sample buffer storage must be shared or private");
    if (!descriptor.sampleCount || descriptor.sampleCount > 16384)
        return fail(MTLCounterSampleBufferErrorInvalid, @"counter sample count out of range");
    // Prefill with the error sentinel so a slot the GPU never sampled resolves as a failed
    // sample, not as timestamp zero.
    NSMutableData *prefill = [NSMutableData dataWithLength:descriptor.sampleCount * sizeof(uint64_t)];
    memset(prefill.mutableBytes, 0xff, prefill.length);
    MTLResourceOptions options = (MTLResourceOptions)descriptor.storageMode << MTLResourceStorageModeShift;
    id<MTLBuffer> backing = [(id<MTLDevice>)self newBufferWithBytes:prefill.bytes length:prefill.length options:options];
    if (!backing)
        return fail(MTLCounterSampleBufferErrorOutOfMemory, @"counter sample buffer allocation failed");
    PLJ110NMV2CounterSampleBuffer *buffer = [PLJ110NMV2CounterSampleBuffer new];
    buffer->_device = (id<MTLDevice>)self;
    buffer->_backing = backing;
    buffer->_sampleCount = descriptor.sampleCount;
    buffer->_storageMode = descriptor.storageMode;
    buffer.label = descriptor.label;
    if (error) *error = nil;
    return buffer;
}
// CPU/GPU clock alignment for counter timestamps. The Mali timestamp is the arch timer
// (cntvct); mach_absolute_time reads the same timer on this kernel, so the GPU timestamp in
// nanoseconds is mach_absolute_time converted by the mach timebase, in the same epoch the
// resolved counter samples use (ticks * 1e9 / timestamp_frequency).
- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
    uint64_t cpu = mach_absolute_time();
    if (cpuTimestamp) *cpuTimestamp = cpu;
    if (gpuTimestamp) {
        static mach_timebase_info_data_t tb;
        if (!tb.denom) mach_timebase_info(&tb);
        *gpuTimestamp = tb.denom ? (uint64_t)((unsigned __int128)cpu * tb.numer / tb.denom) : cpu;
    }
}
- (uint64_t)queryTimestampFrequency { return plj110nmv2_counter_frequency(self); }
@end
