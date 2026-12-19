// SPDX-License-Identifier: MIT
// Test only. Red and cyan bands, with nonzero low bits in packed RAW10.
#pragma once
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "hakios.camera.h"

static uint8_t *test_raw10_color(const struct hakios_camera_frame *f)
{
    static const uint16_t rgb[2][3] = {{843,75,90}, {85,691,931}};
    assert(f->bayer < 4 && f->width && !(f->width % 4) && f->height && !(f->height % 4));
    assert(f->stride >= (size_t)f->width / 4 * 5 && f->stride <= SIZE_MAX / f->height);
    size_t bytes = (size_t)f->stride * f->height;
    uint8_t *raw = malloc(bytes);
    assert(raw);
    memset(raw, 0xa5, bytes);
    for (unsigned r = 0; r < f->height; ++r) {
        uint8_t *p = raw + (size_t)r * f->stride;
        for (unsigned x = 0; x < f->width; x += 4, p += 5) {
            p[4] = 0;
            for (unsigned k = 0; k < 4; ++k) {
                unsigned site = (r & 1) * 2 + (k & 1);
                unsigned channel = site == f->bayer ? 0 : site == 3 - f->bayer ? 2 : 1;
                unsigned code = rgb[r >= f->height / 2][channel];
                p[k] = code >> 2;
                p[4] |= (code & 3) << (k * 2);
            }
        }
    }
    return raw;
}
