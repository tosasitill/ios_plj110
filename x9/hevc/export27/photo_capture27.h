// SPDX-License-Identifier: MIT
#pragma once
#include "../../camera/capture27.h"
#include "../encode27/encode27.h"

// App-side opt-in, only for an authorized live photo session. Keep Start,
// backpressure, caller sample ownership, the serial queue and Stop unchanged.
// Never make preview-only or recording clients pay for the still encoder.
static inline int X9CopyPhotoPreview27(X9Capture27 *session, CMSampleBufferRef *sample)
{
    int error = X9Capture27CopySample(session, sample);
    if (!error) X9HEIC27Prepare();
    return error;
}

#ifdef __OBJC__
static inline int X9EnqueuePhotoPreview27(X9Capture27 *session, AVSampleBufferVideoRenderer *renderer)
{
    int error = X9Capture27Enqueue(session, renderer);
    if (!error) X9HEIC27Prepare();
    return error;
}
#endif
