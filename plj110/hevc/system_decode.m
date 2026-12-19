// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include "system_decode.h"
#include "hevc_bitstream.h"
#include "heif_items.h"

static CGImageRef copy_primary_and_release(CGImageSourceRef src, size_t maxEdge)
{
    if (!src) return NULL;
    CFStringRef type = CGImageSourceGetType(src);
    CGImageRef image = NULL;
    if (type && (CFEqual(type,CFSTR("public.heic")) || CFEqual(type,CFSTR("public.heif")))) {
        size_t primary = CGImageSourceGetPrimaryImageIndex(src);
        if (primary < CGImageSourceGetCount(src)) {
            NSDictionary *settings = @{
                (id)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
                (id)kCGImageSourceCreateThumbnailWithTransform: @YES,
                (id)kCGImageSourceShouldCacheImmediately: @YES,
                (id)kCGImageSourceThumbnailMaxPixelSize: @(maxEdge)
            };
            image = CGImageSourceCreateThumbnailAtIndex(src,primary,(__bridge CFDictionaryRef)settings);
        }
    }
    CFRelease(src);
    return image;
}

CGImageRef PLJ110SystemCopyHEIFPreview(CFURLRef file, size_t maxEdge)
{
    if (!file || ![(__bridge NSURL *)file isFileURL] ||
        !maxEdge || maxEdge > PLJ110_HEVC_MAX_DIM) return NULL;
    return copy_primary_and_release(CGImageSourceCreateWithURL(file,NULL),maxEdge);
}

CGImageRef PLJ110SystemCopyHEIFDataPreview(CFDataRef data, size_t maxEdge)
{
    if (!data || !CFDataGetLength(data) || CFDataGetLength(data) > PLJ110_HEIF_MAX_FILE ||
        !maxEdge || maxEdge > PLJ110_HEVC_MAX_DIM) return NULL;
    return copy_primary_and_release(CGImageSourceCreateWithData(data,NULL),maxEdge);
}

static bool supported(CMVideoFormatDescriptionRef format)
{
    if (!format || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video ||
        CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_HEVC) return false;
    CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format);
    return size.width > 0 && size.height > 0 && (uint32_t)size.width <= PLJ110_HEVC_MAX_DIM &&
           (uint32_t)size.height <= PLJ110_HEVC_MAX_DIM;
}

OSStatus PLJ110SystemCreateHEVC(CMVideoFormatDescriptionRef format, bool softwareOnly,
    VTDecompressionSessionRef *out)
{
    if (!out) return kVTParameterErr;
    *out = NULL;
    if (!supported(format)) return kVTVideoDecoderUnsupportedDataFormatErr;
    NSDictionary *spec = softwareOnly ?
        @{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder:@NO} : nil;
    // Require ordinary CPU-readable planes, not a compressed GPU-only surface.
    NSDictionary *attributes = @{(id)kCVPixelBufferPixelFormatTypeKey: @[
        @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        @(kCVPixelFormatType_420YpCbCr10BiPlanarFullRange)]};
    return VTDecompressionSessionCreate(NULL,format,(__bridge CFDictionaryRef)spec,
        (__bridge CFDictionaryRef)attributes,NULL,out);
}

OSStatus PLJ110SystemCopyHEVCFrame(VTDecompressionSessionRef decoder,
    CMSampleBufferRef sample, CVPixelBufferRef *out)
{
    if (!out) return kVTParameterErr;
    *out = NULL;
    if (!decoder || !sample || CMSampleBufferGetNumSamples(sample) != 1 ||
        !CMSampleBufferDataIsReady(sample)) return kVTParameterErr;
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    if (!supported(format) || !VTDecompressionSessionCanAcceptFormatDescription(decoder,format))
        return kVTVideoDecoderUnsupportedDataFormatErr;
    // No async/temporal flags: the handler completes before this call returns.
    __block OSStatus result = kVTVideoDecoderBadDataErr;
    __block CVPixelBufferRef frame = NULL;
    VTDecodeInfoFlags info = 0;
    OSStatus e = VTDecompressionSessionDecodeFrameWithOutputHandler(decoder,sample,0,&info,
        ^(OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef buffer,
          CMTime pts, CMTime duration) {
            (void)pts; (void)duration;
            if (status) { result = status; return; }
            if (!buffer || (flags & kVTDecodeInfo_FrameDropped)) return;
            frame = CVPixelBufferRetain(buffer);
            result = noErr;
        });
    if (!e) e = result;
    if (!e && (info & kVTDecodeInfo_FrameDropped)) e = kVTVideoDecoderBadDataErr;
    if (e && frame) CVPixelBufferRelease(frame);
    if (!e) *out = frame;
    return e;
}
