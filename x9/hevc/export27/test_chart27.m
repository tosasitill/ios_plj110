// SPDX-License-Identifier: MIT
// macOS host only. Synthetic BGGR RAW10 -> real Capture27 -> HEIC -> ImageIO sRGB.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#define main PLJ110UnusedPreviewMain
#include "../../camera/test_capture27_preview.m"
#undef main
#pragma clang diagnostic pop
#import "export27.h"
#import "photo_capture27.h"
#import <ImageIO/ImageIO.h>

enum { Bars=8 };
static unsigned W=1920, H=1080;
// Black-subtracted linear R, G, B. Saturated patches are excluded from AWB;
// neutral midgrey is the reference. 480 / (1023-64) rounds to sRGB code 188.
static const uint16_t linear[Bars][3] = {
    {959,0,0}, {0,959,0}, {0,0,959}, {0,959,959}, {959,959,0},
    {0,0,0}, {480,480,480}, {959,959,959}
};
static const uint8_t srgb[Bars][3] = {
    {255,0,0}, {0,255,0}, {0,0,255}, {0,255,255}, {255,255,0},
    {0,0,0}, {188,188,188}, {255,255,255}
};

static uint8_t *chart(void)
{
    struct hakios_camera_frame f = test_frame_header(&modes[PLJ110_CAMERA_BACK-1]);
    assert(f.bayer == 3 && f.black == 64 && !(f.width % (4*Bars)));
    source.fixtureBytes = (size_t)f.stride * f.height;
    uint8_t *raw = calloc(1, source.fixtureBytes);
    assert(raw);
    for (unsigned y=0; y<f.height; ++y) {
        uint8_t *p = raw + (size_t)y*f.stride;
        for (unsigned x=0; x<f.width; x+=4, p+=5) {
            for (unsigned i=0; i<4; ++i) {
                unsigned channel = 2 - (y & 1) - (i & 1);
                unsigned v = f.black + linear[x * Bars / f.width][channel];
                p[i] = v >> 2;
                p[4] |= (v & 3) << (2*i);
            }
        }
    }
    source.fixture = raw;
    return raw;
}

static int check_chart(CFDataRef data)
{
    CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
    assert(src && CFEqual(CGImageSourceGetType(src), CFSTR("public.heic")));
    CGImageRef image = CGImageSourceCreateImageAtIndex(src, CGImageSourceGetPrimaryImageIndex(src), NULL);
    assert(image && CGImageGetWidth(image) == W && CGImageGetHeight(image) == H);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL,W,H,8,W*4,space,
        (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    assert(ctx);
    CGContextDrawImage(ctx, CGRectMake(0,0,W,H), image);
    uint8_t *row = (uint8_t *)CGBitmapContextGetData(ctx) + (H/2)*W*4;
    int worst = 0;
    for (unsigned i=0; i<Bars; ++i) {
        uint8_t *patch = row + ((2*i+1)*W/(2*Bars))*4;
        for (int c=0; c<3; ++c) {
            int error = abs(patch[c] - srgb[i][c]);
            if (error > worst) worst = error;
        }
        printf(" %u,%u,%u",patch[0],patch[1],patch[2]);
    }
    // Decode-side comparison only, outside every capture timing interval.
    uint64_t hash = 14695981039346656037ULL;
    const uint8_t *bytes = CGBitmapContextGetData(ctx);
    for (size_t i=0; i<(size_t)W*H*4; ++i)
        hash = (hash ^ bytes[i])*1099511628211ULL;
    printf(" max abs RGB error=%d rgba=%016llx\n",worst,(unsigned long long)hash);
    CGContextRelease(ctx);
    CGColorSpaceRelease(space);
    CGImageRelease(image);
    CFRelease(src);
    return worst;
}

// Host-only timing: a new session per iteration, in-memory RAW transport;
// no sensor, display scheduling, file I/O, PhotoKit or physical shutter lag.
enum { Runs=21, Warmup=3 };
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void report(const char *name, uint64_t *values)
{
    qsort(values,Runs,sizeof(*values),compare);
    printf(" %s_ms=%.3f/%.3f",name,values[Runs/2]/1e6,values[(Runs*95-1)/100]/1e6);
}

static void timing(void)
{
    uint64_t start[Runs], first[Runs], capture[Runs], heic[Runs];
    for (int i=-Warmup; i<Runs; ++i) @autoreleasepool {
        PLJ110Capture27 *s = NULL;
        CMSampleBufferRef preview = NULL, photo = NULL;
        uint64_t a = now();
        assert(!PLJ110Capture27StartFormat(PLJ110_CAMERA_BACK,W,H,30,&s));
        uint64_t b = now();
        assert(!PLJ110Capture27CopySample(s,&preview) && preview);
        uint64_t c = now();
        check_color(preview);
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(preview);
        CFRelease(preview);
        uint64_t d = now();
        assert(!PLJ110Capture27CopySample(s,&photo) && photo);
        uint64_t e = now();
        CFDataRef data = PLJ110HEIC27CopyData(photo,0.9f);
        assert(data && CFDataGetLength(data) > 0);
        uint64_t f = now();
        if (i >= 0) {
            start[i] = b-a; first[i] = c-a; capture[i] = f-d; heic[i] = f-e;
        }
        check_color(photo);
        assert(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(photo),pts) > 0);
        if (i == Runs-1) assert(check_chart(data) <= 5);
        CFRelease(data);
        CFRelease(photo);
        assert(!PLJ110Capture27Stop(&s) && !source.streamOpen && !source.statusOpen);
    }
    printf("Mac memory chart %up n=%d p50/p95",H,Runs);
    report("start",start); report("start_to_sample",first);
    report("copy_to_heic",capture); report("heic_only",heic);
    puts("");
}

static void work(void)
{
    enum { Count=30 };
    PLJ110Capture27 *s = NULL;
    assert(!PLJ110Capture27StartFormat(PLJ110_CAMERA_BACK,W,H,30,&s));
    DemandProbe *sink = [DemandProbe new];
    sink.loseAt = UINT32_MAX;
    AVSampleBufferVideoRenderer *renderer = (AVSampleBufferVideoRenderer *)(id)sink;
    unsigned tick = 0;
    for (int phase=-1; phase<3; ++phase) {
        unsigned reads = source.reads, emitted = sink.queued, renders = renderCount;
        uint64_t cpu = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID), a = now();
        for (int i=0; i<(phase<0 ? 3 : Count); ++i) @autoreleasepool {
            // Full-speed host run with nominal 30 Hz SOFs, no artificial sleep.
            uint64_t sof = 100 + CMClockConvertHostTimeToSystemUnits(CMTimeMake(tick++,30));
            assert(sof < UINT32_MAX-10);
            source.head.sof_time_lo = (uint32_t)sof;
            source.head.time = sof + 10;
            sink.untilRead = phase == 1 ? 0 : phase == 2 ? source.reads + 1 : UINT32_MAX;
            assert(PLJ110Capture27Enqueue(s,renderer) == (phase > 0 ? EAGAIN : 0));
        }
        uint64_t b = now();
        cpu = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID) - cpu;
        if (phase < 0) continue;
        assert(source.reads-reads == (phase == 1 ? 0 : Count));
        assert(sink.queued-emitted == (phase == 0 ? Count : 0));
        printf("host %s n=%d reads=%u renders=%u enqueued=%u mean_ms=%.4f cpu_ms=%.4f\n",
            phase == 0 ? "active" : phase == 1 ? "idle" : "withdrawn",Count,
            source.reads-reads,renderCount-renders,sink.queued-emitted,(b-a)/1e6/Count,cpu/1e6/Count);
    }
    assert(!PLJ110Capture27Stop(&s) && !source.streamOpen && !source.statusOpen);
}

// Fresh process per case. No trial photos to prime the encoder. With three
// preview frames the request targets 100 ms after open; both cases follow
// the same nominal 30 Hz SOFs and release each preview before the next one.
static void first_photo(bool prepare, unsigned previews)
{
    PLJ110Capture27 *s = NULL;
    uint64_t start = now();
    assert(!PLJ110Capture27StartFormat(PLJ110_CAMERA_BACK,W,H,30,&s));
    uint64_t opened = now(), first = 0, firstWait = 0, firstDone = 0, hot[5];
    for (unsigned i=0; i<previews+6; ++i) @autoreleasepool {
        if (previews == 3 && i <= previews) {
            uint64_t target = start + (uint64_t)i*NSEC_PER_SEC/30;
            uint64_t t = now();
            if (target > t) usleep((useconds_t)((target-t)/1000));
        }
        uint64_t sof = 100 + CMClockConvertHostTimeToSystemUnits(CMTimeMake(i,30));
        assert(sof < UINT32_MAX-10);
        source.head.sof_time_lo = (uint32_t)sof;
        source.head.time = sof + 10;
        CMSampleBufferRef sample = NULL;
        uint64_t requested = now();
        int rc = i < previews && prepare ? PLJ110CopyPhotoPreview27(s,&sample)
                                         : PLJ110Capture27CopySample(s,&sample);
        assert(!rc && sample);
        if (!i) first = now();
        if (i >= previews) {
            CFDataRef data = PLJ110HEIC27CopyData(sample,0.9f);
            assert(data && CFDataGetLength(data) > 0);
            uint64_t ready = now();
            if (i == previews) {
                firstWait = ready-requested;
                firstDone = ready;
                assert(check_chart(data) <= 5);
            } else hot[i-previews-1] = ready-requested;
            CFRelease(data);
        }
        check_color(sample);
        assert(!CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample),
                              CMClockMakeHostTimeFromSystemUnits(sof)));
        CFRelease(sample);
    }
    assert(source.reads == previews+6 && renderCount == source.reads);
    assert(!PLJ110Capture27Stop(&s) && !source.streamOpen && !source.statusOpen);
    qsort(hot,5,sizeof(*hot),compare);
    printf("Mac cold prepare=%u preview=%u open=%.3f first_sample=%.3f request_to_HEIC=%.3f start_to_HEIC=%.3f warm5_p50=%.3f ms\n",
           prepare,previews,(opened-start)/1e6,(first-start)/1e6,firstWait/1e6,(firstDone-start)/1e6,hot[2]/1e6);
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1],"--first-photo")) {
            const char *mode = argv[2];
            bool immediate = !strcmp(mode,"immediate");
            bool overlap = !strcmp(mode,"overlap");
            bool prepared = !strcmp(mode,"prepared");
            assert(immediate || overlap || prepared || !strcmp(mode,"lazy"));
            uint8_t *raw = chart();
            first_photo(prepared || overlap,immediate ? 0 : overlap ? 1 : 3);
            source.fixture = NULL;
            free(raw);
            return 0;
        }
        bool uhd = argc == 2 && !strcmp(argv[1],"--timing-uhd");
        bool profile = argc == 2 && !strcmp(argv[1],"--work");
        assert(argc == 1 || profile || uhd || (argc == 2 && !strcmp(argv[1],"--timing")));
        if (uhd) { W = PLJ110UHDWidth; H = PLJ110UHDHeight; }
        uint8_t *raw = chart();
        if (argc == 2) {
            if (profile) work(); else timing();
            source.fixture = NULL;
            free(raw);
            return 0;
        }
        PLJ110Capture27 *s = NULL;
        assert(!PLJ110Capture27StartFormat(PLJ110_CAMERA_BACK,W,H,30,&s));
        DemandProbe *sink = [DemandProbe new];
        sink.loseAt = UINT32_MAX;
        AVSampleBufferVideoRenderer *renderer = (AVSampleBufferVideoRenderer *)(id)sink;
        assert(PLJ110EnqueuePhotoPreview27(s,renderer) == EAGAIN && !source.reads);
        sink.untilRead = UINT32_MAX;
        assert(!PLJ110EnqueuePhotoPreview27(s,renderer) && sink.queued == 1);
        // Stopping during prepare must not extend camera ownership. Immediately
        // reopen and take a real test shot using the same evictable context.
        assert(!PLJ110Capture27Stop(&s) && !source.streamOpen && !source.statusOpen);
        assert(!PLJ110Capture27StartFormat(PLJ110_CAMERA_BACK,W,H,30,&s));
        CMSampleBufferRef sample = NULL;
        assert(!PLJ110Capture27CopySample(s,&sample) && sample);
        check_color(sample);
        CFDataRef data = PLJ110HEIC27CopyData(sample,0.9f);
        assert(data);
        int worst = check_chart(data);
        CFRelease(data);
        CFRelease(sample);
        assert(!PLJ110Capture27Stop(&s));
        source.fixture = NULL;
        free(raw);
        return worst > 5;
    }
}
