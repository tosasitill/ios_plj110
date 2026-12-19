// SPDX-License-Identifier: MIT
#import "system_render_probe.h"
#include <sys/resource.h>
#include <time.h>

static uint64_t ticks(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

@implementation PLJ110RenderProbe {
    id<MTLDevice> _device;
    id<MTLTexture> _texture;
    PLJ110SystemRenderer *_renderer;
    BOOL _reuse, _active, _failed;
    PLJ110RenderedTexture _last;
    unsigned _completed, _withdrawn, _timed;
    uint64_t _warm;
    double _kernel;
    struct rusage _start;
}

- (instancetype)initWithReuse:(BOOL)reuse
{
    self = [super init];
    if (!self) return nil;
    _device = MTLCreateSystemDefaultDevice();
    if (!_device || getrusage(RUSAGE_SELF,&_start)) return nil;
    _reuse = reuse;
    return self;
}

- (void)observe:(const PLJ110RenderedTexture *)receipt
{
    if (!receipt) {
        if (!_active) _failed = YES;
        _active = NO;
        _withdrawn++;
        return;
    }
    _last = *receipt;
    ++_completed;
    _active = YES;
    if (_completed > 1 && receipt->kernelSeconds > 0) {
        _kernel += receipt->kernelSeconds;
        ++_timed;
    }
}

- (BOOL)draw:(CVPixelBufferRef)pixel image:(CGImageRef)image
{
    uint64_t start = ticks();
    size_t w = pixel ? CVPixelBufferGetWidth(pixel) : CGImageGetWidth(image);
    size_t h = pixel ? CVPixelBufferGetHeight(pixel) : CGImageGetHeight(image);
    if (!_renderer) {
        __weak PLJ110RenderProbe *observer = self;
        _renderer = [[PLJ110SystemRenderer alloc] initWithDevice:_device publisher:^(const PLJ110RenderedTexture *r) {
            [observer observe:r];
        }];
    }
    if (!_texture) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:w height:h mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared; // Probe reads back only a sample of the first frame.
        _texture = [_device newTextureWithDescriptor:d];
    }
    unsigned before = _completed;
    BOOL ok = pixel ? [_renderer renderPixel:pixel toTexture:_texture] :
                      [_renderer renderImage:image toTexture:_texture];
    uint64_t elapsed = ticks() - start;
    if (!ok || !_active || _failed || _completed != before + 1 || _last.width != w ||
        _last.height != h || _last.targetFormat != MTLPixelFormatBGRA8Unorm ||
        _last.sourceFormat != (pixel ? CVPixelBufferGetPixelFormatType(pixel) : 0)) return NO;
    if (before) _warm += elapsed;
    else {
        // Check the destination, not merely the source or a successful submission.
        uint8_t texels[32*4];
        unsigned lo=255, hi=0;
        size_t n = MIN(w,32);
        for (unsigned i=0; i<32; ++i) {
            [_texture getBytes:texels bytesPerRow:4*n fromRegion:MTLRegionMake2D(
                (w-n)*i/31,h/2,n,1) mipmapLevel:0];
            for (size_t j=0; j<n; ++j) {
                unsigned g = texels[4*j+1];
                if (g<lo) lo=g;
                if (g>hi) hi=g;
            }
        }
        printf("Metal target=%zux%zu BGRA8 green=%u..%u first_render_ms=%.3f\n",
               w,h,lo,hi,elapsed/1e6);
    }
    if (!_reuse) {
        [_renderer close];
        _renderer = nil;
        _texture = nil;
    }
    return YES;
}

- (BOOL)drawPixel:(CVPixelBufferRef)pixel { return pixel && [self draw:pixel image:NULL]; }
- (BOOL)drawImage:(CGImageRef)image { return image && [self draw:NULL image:image]; }

- (BOOL)finish
{
    [_renderer close];
    [_renderer close];
    struct rusage end;
    if (!_completed || _failed || _active || _withdrawn != (_reuse ? 1 : _completed) ||
        getrusage(RUSAGE_SELF,&end)) return NO;
    double cpu = (end.ru_utime.tv_sec + end.ru_stime.tv_sec - _start.ru_utime.tv_sec - _start.ru_stime.tv_sec)*1e3 +
        (end.ru_utime.tv_usec + end.ru_stime.tv_usec - _start.ru_utime.tv_usec - _start.ru_stime.tv_usec)/1e3;
    printf("scope=app backend=CI+Metal reuse=%u completed=%u withdrawals=%u cpu_ms=%.3f peak_rss_MiB=%.2f",
        (unsigned)_reuse,_completed,_withdrawn,cpu,end.ru_maxrss/1048576.0);
    if (_completed>1) printf(" warm_render_ms=%.3f",_warm/1e6/(_completed-1));
    if (_timed) printf(" ci_kernel_ms=%.3f timed=%u",1000*_kernel/_timed,_timed);
    putchar('\n');
    return YES;
}
@end
