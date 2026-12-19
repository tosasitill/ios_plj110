// SPDX-License-Identifier: MIT
#pragma once
#include "../../camera/capture27.h"
#include "../encode27/encode27.h"

// App-side opt-in, only for an authorized live photo session. Keep Start,
// backpressure, caller sample ownership, the serial queue and Stop unchanged.
// Never make preview-only or recording clients pay for the still encoder.
static inline int PLJ110CopyPhotoPreview27(PLJ110Capture27 *session, CMSampleBufferRef *sample)
{
    int error = PLJ110Capture27CopySample(session, sample);
    if (!error) PLJ110HEIC27Prepare();
    return error;
}

#ifdef __OBJC__
static inline int PLJ110EnqueuePhotoPreview27(PLJ110Capture27 *session, AVSampleBufferVideoRenderer *renderer)
{
    int error = PLJ110Capture27Enqueue(session, renderer);
    if (!error) PLJ110HEIC27Prepare();
    return error;
}
#endif
