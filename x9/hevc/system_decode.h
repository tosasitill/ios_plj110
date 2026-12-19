// SPDX-License-Identifier: MIT
// Explicit in-app clients of the public system codecs. No decoder registration.
#pragma once
#include <CoreGraphics/CoreGraphics.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

// Unprotected, local HEIC/HEIF primary display image (not a tile, auxiliary
// map or full HDR export). Orientation applied. Caller releases with CGImageRelease.
CGImageRef PLJ110SystemCopyHEIFPreview(CFURLRef file, size_t maxEdge) CF_RETURNS_RETAINED;

// Data must remain immutable during the call; same semantics as the file variant.
CGImageRef PLJ110SystemCopyHEIFDataPreview(CFDataRef data, size_t maxEdge) CF_RETURNS_RETAINED;

// One session per stream/format, serialized off the main queue. false allows
// platform selection; true specifically disallows hardware. Invalidate + CFRelease.
OSStatus PLJ110SystemCreateHEVC(CMVideoFormatDescriptionRef format, bool softwareOnly,
    VTDecompressionSessionRef *out);
// Pass one unencrypted hvc1 sample in decode order. Owned, read-only output
// in DECODE order; use the input sample's PTS for presentation. Stop on error.
OSStatus PLJ110SystemCopyHEVCFrame(VTDecompressionSessionRef decoder,
    CMSampleBufferRef sample, CVPixelBufferRef *out);

#ifdef __cplusplus
}
#endif
