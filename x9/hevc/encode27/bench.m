// SPDX-License-Identifier: MIT
// macOS only: generated, moving 420f bars. No camera access, files or devices.
#import <Foundation/Foundation.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include "encode27.h"
#import "pool27.h"
#include "system_decode.h"

#if !TARGET_OS_OSX
#error Host benchmark only
#endif

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) do { OSStatus s_ = (x); if (s_) { fprintf(stderr, "%s: %d\n", #x, (int)s_); exit(1); } } while (0)

enum { Frames = 120, Stills = 11, FPS = 30 };
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
static double peak(void)
{
    struct rusage usage;
    REQUIRE(!getrusage(RUSAGE_SELF, &usage));
    return usage.ru_maxrss / 1048576.0;
}

static uint64_t processCPU(void) { return clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID); }
static uint64_t fixtureCPU, retries;
static PLJ110InputPool27 *gate;

static CMSampleBufferRef fixture(CVPixelBufferPoolRef pool, int i)
{
    CVPixelBufferRef pixel = NULL;
#if defined(PLJ110_BENCH_POLL)
    NSDictionary *limit = @{(id)kCVPixelBufferPoolAllocationThresholdKey: @3};
    uint64_t deadline = now() + 3000000000ull;
    CVReturn r;
    while ((r = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, pool,
        (__bridge CFDictionaryRef)limit, &pixel)) == kCVReturnWouldExceedAllocationThreshold) {
        REQUIRE(now() < deadline);
        ++retries;
        usleep(100);
    }
    OK(r);
#else
    (void)pool;
    OK([gate acquire:&pixel until:dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC)]);
#endif
    uint64_t generate = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    OK(CVPixelBufferLockBaseAddress(pixel, 0));
    size_t w = CVPixelBufferGetWidth(pixel), h = CVPixelBufferGetHeight(pixel);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 0);
    uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pixel, 0);
    size_t split = (1 + i % 7) * w / 8;
    for (size_t row = 0; row < h; ++row, y += stride) {
        memset(y, 32, split);
        memset(y + split, 224, w - split);
    }
    // Colored stripe at the top; distinguish swapped/lost chroma from valid luma.
    stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 1);
    uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pixel, 1);
    memset(uv, 128, stride * (h / 2));
    for (size_t row = 0; row < h / 8; ++row, uv += stride)
        for (size_t x = 0; x < w; x += 2) { uv[x] = 64; uv[x + 1] = 192; }
    OK(CVPixelBufferUnlockBaseAddress(pixel, 0));
    CMSampleBufferRef sample = NULL;
    CMVideoFormatDescriptionRef desc = NULL;
    OK(CMVideoFormatDescriptionCreateForImageBuffer(NULL, pixel, &desc));
    CMSampleTimingInfo timing = {kCMTimeInvalid, CMTimeMake(i, FPS), kCMTimeInvalid};
    OK(CMSampleBufferCreateReadyWithImageBuffer(NULL, pixel, desc, &timing, &sample));
    CFRelease(desc);
    CVPixelBufferRelease(pixel);
    fixtureCPU += clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - generate;
    return sample;
}

typedef struct {
    uint64_t start, end;
    CMSampleBufferRef sample;
} Slot;

static void receive(void *context, void *source, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
    (void)context;
    Slot *slot = source;
    OK(status);
    REQUIRE(!(flags & kVTEncodeInfo_FrameDropped) && sample && !slot->sample);
    slot->end = now();
    slot->sample = (CMSampleBufferRef)CFRetain(sample);
}

static void checkVideo(Slot *slots, size_t w, size_t h)
{
    VTDecompressionSessionRef decoder = NULL;
    OK(PLJ110SystemCreateHEVC(CMSampleBufferGetFormatDescription(slots[0].sample), false, &decoder));
    for (int i = 0; i < Frames; ++i) @autoreleasepool {
        CMSampleBufferRef sample = slots[i].sample;
        REQUIRE(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), CMTimeMake(i, FPS)) == 0);
        CVPixelBufferRef pixel = NULL;
        OK(PLJ110SystemCopyHEVCFrame(decoder, sample, &pixel));
        REQUIRE(CVPixelBufferGetWidth(pixel) == w && CVPixelBufferGetHeight(pixel) == h);
        OSType fmt = CVPixelBufferGetPixelFormatType(pixel);
        REQUIRE(fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        OK(CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly));
        const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pixel, 0);
        y += CVPixelBufferGetBytesPerRowOfPlane(pixel, 0) * (h / 2);
        for (int j = 0; j < 8; ++j) {
            uint8_t v = y[(2 * j + 1) * w / 16];
            REQUIRE(j <= i % 7 ? v < 65 : v > 190);
        }
        const uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pixel, 1);
        uv += CVPixelBufferGetBytesPerRowOfPlane(pixel, 1) * (h / 16);
        REQUIRE(uv[w / 2] < 95 && uv[w / 2 + 1] > 160);
        OK(CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly));
        CVPixelBufferRelease(pixel);
        CFRelease(sample);
    }
    VTDecompressionSessionInvalidate(decoder);
    CFRelease(decoder);
}

static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void video(CVPixelBufferPoolRef pool, int w, int h)
{
    PLJ110Encoder27 *encoder = NULL;
    Slot slots[Frames] = {0};
    uint64_t begin = now();
    OK(PLJ110HEVC27Create(w, h, FPS, w > 1920 ? 24000000 : 8000000, receive, NULL, &encoder));
    uint64_t ready = now(), before = processCPU();
    REQUIRE(PLJ110HEVC27Encode(encoder, NULL, NULL) == kVTParameterErr);
    for (int i = 0; i < Frames; ++i) @autoreleasepool {
        CMSampleBufferRef sample = fixture(pool, i);
        slots[i].start = now();
        OK(PLJ110HEVC27Encode(encoder, sample, &slots[i]));
        if (!i) REQUIRE(PLJ110HEVC27Encode(encoder, sample, NULL) == kVTParameterErr);
        CFRelease(sample);
    }
    int hardware = PLJ110HEVC27Hardware(encoder);
    OK(PLJ110HEVC27Finish(&encoder));
    uint64_t end = now(), lat[Frames];
    uint64_t cpu = processCPU() - before;
    REQUIRE(cpu >= fixtureCPU);
    double rss = peak();
    for (int i = 0; i < Frames; ++i) {
        REQUIRE(slots[i].sample && CMSampleBufferGetTotalSampleSize(slots[i].sample) > 0);
        lat[i] = slots[i].end - slots[i].start;
    }
    uint64_t first = lat[0];
    qsort(lat, Frames, sizeof(*lat), compare);
    checkVideo(slots, w, h);
    printf("HEVC %dx%d n=%d hw=%d init_ms=%.2f first_ms=%.2f p50_ms=%.2f p95_ms=%.2f "
           "total_ms=%.2f fps=%.2f peak_MiB=%.2f process_cpu_ms=%.2f nonfill_cpu_ms=%.2f polls=%llu pixels=PASS\n", w, h, Frames, hardware,
           (ready - begin)/1e6, first/1e6, lat[Frames/2-1]/1e6, lat[Frames*95/100-1]/1e6,
           (end-ready)/1e6, Frames*1e9/(end-ready), rss, cpu/1e6, (cpu-fixtureCPU)/1e6, retries);
}

static void still(CVPixelBufferPoolRef pool, size_t w, size_t h)
{
    uint64_t times[Stills], warmCPU = 0;
    REQUIRE(!PLJ110HEIC27CopyData(NULL, 0.9f));
    double rss = 0;
    for (int i = 0; i < Stills; ++i) @autoreleasepool {
        CMSampleBufferRef sample = fixture(pool, i);
        if (!i) REQUIRE(!PLJ110HEIC27CopyData(sample, NAN));
        uint64_t before = processCPU(), start = now();
        CFDataRef data = PLJ110HEIC27CopyData(sample, 0.9f);
        times[i] = now() - start;
        if (i) warmCPU += processCPU() - before;
        CFRelease(sample);
        REQUIRE(data);
        CGImageRef image = PLJ110SystemCopyHEIFDataPreview(data, w);
        REQUIRE(image && CGImageGetWidth(image) == w && CGImageGetHeight(image) == h);
        uint8_t rgba[8][128][4] = {0};
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(rgba, 128, 8, 8, 128 * 4, cs,
            kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        REQUIRE(ctx);
        CGContextDrawImage(ctx, CGRectMake(0, 0, 128, 8), image);
        for (int j = 0; j < 8; ++j)
            REQUIRE(j <= i % 7 ? rgba[4][j*16+8][1] < 75 : rgba[4][j*16+8][1] > 175);
        REQUIRE(rgba[0][120][0] > rgba[0][120][2] + 55);
        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
        CGImageRelease(image);
        CFRelease(data);
        rss = peak();
    }
    qsort(times+1, Stills-1, sizeof(*times), compare);
    printf("HEIC %zux%zu n=%d first_ms=%.2f warm_p50_ms=%.2f warm_max_ms=%.2f "
           "roundtrip_peak_MiB=%.2f warm_cpu_ms_per_image=%.2f pixels=PASS\n", w, h, Stills, times[0]/1e6,
           times[(Stills-1)/2]/1e6, times[Stills-1]/1e6, rss, warmCPU/(Stills-1)/1e6);
}

static void checkPool(CVPixelBufferPoolRef pool)
{
    PLJ110InputPool27 *one = [[PLJ110InputPool27 alloc] initWithPool:pool limit:1];
    REQUIRE(one);
    REQUIRE([one acquire:NULL until:DISPATCH_TIME_NOW] == kCVReturnInvalidArgument);
    CVPixelBufferRef held = NULL, other = NULL;
    OK([one acquire:&held until:DISPATCH_TIME_NOW]);
    REQUIRE([one acquire:&other until:DISPATCH_TIME_NOW] == kCVReturnWouldExceedAllocationThreshold);
    REQUIRE(!other);
    CVPixelBufferRelease(held);
    OK([one acquire:&other until:dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)]);
    CVPixelBufferRelease(other);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        REQUIRE(argc == 3 && (!strcmp(argv[1], "video") || !strcmp(argv[1], "still")));
        REQUIRE(!strcmp(argv[2], "1080") || !strcmp(argv[2], "2160"));
        int h = atoi(argv[2]), w = h*16/9;
        NSDictionary *attrs = @{
            (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
            (id)kCVPixelBufferWidthKey: @(w), (id)kCVPixelBufferHeightKey: @(h),
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
        };
        CVPixelBufferPoolRef pool = NULL;
        OK(CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)attrs, &pool));
#if !defined(PLJ110_BENCH_POLL)
        gate = [[PLJ110InputPool27 alloc] initWithPool:pool limit:3];
        REQUIRE(gate);
#endif
        if (!strcmp(argv[1], "video")) video(pool, w, h); else still(pool, w, h);
        gate = nil;
        CVPixelBufferPoolFlush(pool, kCVPixelBufferPoolFlushExcessBuffers);
        checkPool(pool);
        CVPixelBufferPoolRelease(pool);
        return 0;
    }
}
