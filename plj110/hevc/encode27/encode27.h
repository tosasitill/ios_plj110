// SPDX-License-Identifier: MIT
#pragma once
#include <VideoToolbox/VideoToolbox.h>

// Serial capture queue, not the UI thread. Input: borrowed 420f CMSampleBuffers
// from PLJ110Capture27CopySample (BT.601 matrix, BT.709 primaries, sRGB transfer).
// Do not submit other colour encodings. Consumer owns the callback context through Finish.
// The callback must check status, dropped-frame flags and the borrowed sample.
typedef struct PLJ110Encoder27 PLJ110Encoder27;
OSStatus PLJ110HEVC27Create(int width, int height, int nominalFPS, int bitsPerSecond,
                         VTCompressionOutputCallback callback, void *context, PLJ110Encoder27 **out);
OSStatus PLJ110HEVC27Encode(PLJ110Encoder27 *encoder, CMSampleBufferRef sample, void *frameContext);
// Drain even on early exit. Do not call from the callback.
OSStatus PLJ110HEVC27Finish(PLJ110Encoder27 **encoder);
// 1 hardware, 0 software, -1 unknown (including iOS).
int PLJ110HEVC27Hardware(PLJ110Encoder27 *encoder);

// Nonblocking opt-in for photo mode after successful camera start. Shares
// the lazy context with CopyData; neither reads nor retains a camera frame.
void PLJ110HEIC27Prepare(void);

// Synchronous still capture; release the returned data with CFRelease.
// Returns NULL if no working HEIC exporter is available. No JPEG substitution.
CFDataRef PLJ110HEIC27CopyData(CMSampleBufferRef sample, float quality) CF_RETURNS_RETAINED;
