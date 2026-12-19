// SPDX-License-Identifier: MIT
#import "pool27.h"

@implementation PLJ110InputPool27 {
    CVPixelBufferPoolRef _pool;
    NSDictionary *_limits;
    id _observation;
    dispatch_semaphore_t _ready;
}

- (instancetype)initWithPool:(CVPixelBufferPoolRef)pool limit:(NSUInteger)limit
{
    if (!(self = [super init]) || !pool || !limit) return nil;
    _pool = CVPixelBufferPoolRetain(pool);
    _limits = @{(id)kCVPixelBufferPoolAllocationThresholdKey: @(limit)};
    // Arm before first allocation. A release between the threshold error and
    // wait leaves a credit. Recheck on every wake; notification is not a lease.
    dispatch_semaphore_t signal = _ready = dispatch_semaphore_create(0);
    _observation = [NSNotificationCenter.defaultCenter
        addObserverForName:(__bridge NSString *)kCVPixelBufferPoolFreeBufferNotification
        object:(__bridge id)pool queue:nil usingBlock:^(NSNotification *notification) {
            (void)notification;
            dispatch_semaphore_signal(signal);
        }];
    return self;
}

- (CVReturn)acquire:(CVPixelBufferRef *)pixel until:(dispatch_time_t)deadline
{
    if (!pixel) return kCVReturnInvalidArgument;
    *pixel = NULL;
    CVReturn status;
    do {
        status = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, _pool,
            (__bridge CFDictionaryRef)_limits, pixel);
        if (status != kCVReturnWouldExceedAllocationThreshold) return status;
    } while (!dispatch_semaphore_wait(_ready, deadline));
    return status;
}

- (void)dealloc
{
    if (_observation) [NSNotificationCenter.defaultCenter removeObserver:_observation];
    if (_pool) CVPixelBufferPoolRelease(_pool);
}
@end
