#pragma once
#include <dispatch/dispatch.h>
#include "camera_isp.h"

enum { Width = 1280, Height = 720, PLJ110UHDWidth = 3840, PLJ110UHDHeight = 2160 };

static inline bool plj110_render27_size(const struct isp *isp, const struct hakios_camera_frame *f,
                                   const uint8_t *raw, uint8_t *y, size_t ys, uint8_t *uv, size_t uvs,
                                   uint32_t width, uint32_t height)
{
    bool uhd = width == PLJ110UHDWidth && height == PLJ110UHDHeight;
    if (!uhd && !(width == Width && height == Height) && !(width == 1920 && height == 1080))
        return false;
    if (!f || width > f->width || height > f->height) return false;
    // Divide pairs of rows so two workers never share a chroma row.
    const size_t strips = uhd ? 8 : 4;
    bool results[8] = {false};
    bool *completed = results;
    dispatch_apply(strips, DISPATCH_APPLY_AUTO, ^(size_t i) {
        uint32_t first = (height / 2 * i / strips) * 2;
        uint32_t end = (height / 2 * (i + 1) / strips) * 2;
        // Full Bayer demosaic at UHD, not enlargement of the half-size preview.
        completed[i] = (uhd ? isp_render_still_nv12 : isp_render_nv12)(
            isp, f, raw, y, ys, uv, uvs, width, height, first, end, false);
    });
    for (size_t i = 0; i < strips; ++i) if (!results[i]) return false;
    return true;
}
static inline bool plj110_render27(const struct isp *isp, const struct hakios_camera_frame *f,
                               const uint8_t *raw, uint8_t *y, size_t ys, uint8_t *uv, size_t uvs)
{
    return plj110_render27_size(isp,f,raw,y,ys,uv,uvs,Width,Height);
}
