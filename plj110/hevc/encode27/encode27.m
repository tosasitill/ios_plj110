// SPDX-License-Identifier: MIT
#import <CoreImage/CoreImage.h>
#import <ImageIO/ImageIO.h>
#import "encode27.h"

struct PLJ110Encoder27 {
    VTCompressionSessionRef vt;
    int width, height;
    CMTime last;
};

static CVPixelBufferRef pixels(CMSampleBufferRef sample)
{
    if (!sample || !CMSampleBufferIsValid(sample) || !CMSampleBufferDataIsReady(sample))
        return NULL;
    CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer(sample);
    if (!pixel || CVPixelBufferGetPixelFormatType(pixel) != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
        return NULL;
    return pixel;
}

OSStatus PLJ110HEVC27Create(int width, int height, int fps, int bps,
                         VTCompressionOutputCallback callback, void *context, PLJ110Encoder27 **out)
{
    if (!out) return kVTParameterErr;
    *out = NULL;
    if (width <= 0 || height <= 0 || ((width | height) & 1) || fps <= 0 || bps <= 0 || !callback)
        return kVTParameterErr;
    PLJ110Encoder27 *e = calloc(1, sizeof(*e));
    if (!e) return kVTAllocationFailedErr;
    e->width = width;
    e->height = height;
    e->last = kCMTimeInvalid;
    NSDictionary *spec = nil;
#if TARGET_OS_OSX
#if defined(PLJ110_BENCH_NO_HW)
    NSNumber *enabled = @NO;
#else
    NSNumber *enabled = @YES;
#endif
    spec = @{(__bridge id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: enabled};
#endif
    NSDictionary *source = @{
        (__bridge id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    OSStatus status = VTCompressionSessionCreate(NULL, width, height, kCMVideoCodecType_HEVC,
        (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)source, NULL, callback, context, &e->vt);
    if (status) { free(e); return status; }
    NSDictionary *options = @{
        // Match the Capture27 420f ISP contract. VT can otherwise choose
        // BT.709 matrix and transfer at HD even when the input is tagged.
        (__bridge id)kVTCompressionPropertyKey_YCbCrMatrix: (__bridge id)kCVImageBufferYCbCrMatrix_ITU_R_601_4,
        (__bridge id)kVTCompressionPropertyKey_ColorPrimaries: (__bridge id)kCVImageBufferColorPrimaries_ITU_R_709_2,
        (__bridge id)kVTCompressionPropertyKey_TransferFunction: (__bridge id)kCVImageBufferTransferFunction_sRGB,
        (__bridge id)kVTCompressionPropertyKey_RealTime: @YES,
        (__bridge id)kVTCompressionPropertyKey_AllowFrameReordering: @NO,
        (__bridge id)kVTCompressionPropertyKey_ExpectedFrameRate: @(fps),
        (__bridge id)kVTCompressionPropertyKey_AverageBitRate: @(bps),
        (__bridge id)kVTCompressionPropertyKey_MaxKeyFrameInterval: @(fps)
    };
    status = VTSessionSetProperties(e->vt, (__bridge CFDictionaryRef)options);
    if (!status) status = VTCompressionSessionPrepareToEncodeFrames(e->vt);
    if (status) {
        VTCompressionSessionInvalidate(e->vt);
        CFRelease(e->vt);
        free(e);
        return status;
    }
    *out = e;
    return noErr;
}

OSStatus PLJ110HEVC27Encode(PLJ110Encoder27 *e, CMSampleBufferRef sample, void *frameContext)
{
    CVPixelBufferRef pixel = pixels(sample);
    if (!e || !pixel || CVPixelBufferGetWidth(pixel) != (size_t)e->width ||
        CVPixelBufferGetHeight(pixel) != (size_t)e->height) return kVTParameterErr;
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    if (!CMTIME_IS_NUMERIC(pts) || (CMTIME_IS_VALID(e->last) && CMTimeCompare(pts, e->last) <= 0))
        return kVTParameterErr;
    // Preserve the camera's host timestamp and unknown duration. No RGB staging.
    OSStatus status = VTCompressionSessionEncodeFrame(e->vt, pixel, pts,
        CMSampleBufferGetDuration(sample), NULL, frameContext, NULL);
    if (!status) e->last = pts;
    return status;
}

int PLJ110HEVC27Hardware(PLJ110Encoder27 *e)
{
#if TARGET_OS_OSX
    CFTypeRef value = NULL;
    if (e && !VTSessionCopyProperty(e->vt, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                    NULL, &value) && value) {
        int result = value == kCFBooleanTrue ? 1 : value == kCFBooleanFalse ? 0 : -1;
        CFRelease(value);
        return result;
    }
#else
    (void)e;
#endif
    return -1;
}

OSStatus PLJ110HEVC27Finish(PLJ110Encoder27 **ptr)
{
    if (!ptr || !*ptr) return kVTParameterErr;
    PLJ110Encoder27 *e = *ptr;
    OSStatus status = VTCompressionSessionCompleteFrames(e->vt, kCMTimeInvalid);
    VTCompressionSessionInvalidate(e->vt);
    CFRelease(e->vt);
    free(e);
    *ptr = NULL;
    return status;
}

static CIContext *photo_context(void)
{
    static NSCache<NSString *, CIContext *> *cache;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        cache = [NSCache new];
        cache.countLimit = 1;
    });
    // Serialize only creation. A concurrent shutter can join a running
    // prepare. The cache may shed an unused context under memory pressure;
    // a caller keeps its own strong reference throughout an encode.
    @synchronized (cache) {
        CIContext *context = [cache objectForKey:@"still"];
        if (!context) {
            context = [CIContext contextWithOptions:@{kCIContextCacheIntermediates: @NO}];
            if (context) [cache setObject:context forKey:@"still"];
        }
        return context;
    }
}

void PLJ110HEIC27Prepare(void)
{
    // Optional, only for an explicitly opened photo session. No sample,
    // capture state, file or caller-owned storage is retained by this work.
    static dispatch_once_t submitted;
    dispatch_once(&submitted, ^{
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            @autoreleasepool { (void)photo_context(); }
        });
    });
}

CFDataRef PLJ110HEIC27CopyData(CMSampleBufferRef sample, float quality)
{
    CVPixelBufferRef pixel = pixels(sample);
    if (!pixel || !(quality >= 0 && quality <= 1)) return NULL;
    CIContext *context = photo_context();
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!rgb) return NULL;
    CIImage *image = [CIImage imageWithCVPixelBuffer:pixel];
    NSDictionary *options = @{(__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @(quality)};
    NSData *data = [context HEIFRepresentationOfImage:image format:kCIFormatRGBA8
                                          colorSpace:rgb options:options];
    CGColorSpaceRelease(rgb);
    return data.length ? (__bridge_retained CFDataRef)data : NULL;
}
