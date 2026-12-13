// Copyright (c) lezginskiy <xanother-x12@proton.me>
// Copyright (c) fluent1s (akemi) <m1st1kad3ad1y@gmail.com>
// SPDX-License-Identifier: MIT

#include "cpu.h"

#include <string.h>
void x12_cpu_fill(uint32_t *fb, uint32_t fb_w, uint32_t fb_h,
                  const struct x12_rect *r, uint32_t color) {
    // clip to the framebuffer, a negative origin must not wrap around
    // into a huge unsigned index and land outside the buffer
    int32_t x0 = r->x < 0 ? 0 : r->x;
    int32_t y0 = r->y < 0 ? 0 : r->y;
    int32_t x1 = r->x + (int32_t)r->w < (int32_t)fb_w
                     ? r->x + (int32_t)r->w
                     : (int32_t)fb_w;
    int32_t y1 = r->y + (int32_t)r->h < (int32_t)fb_h
                     ? r->y + (int32_t)r->h
                     : (int32_t)fb_h;
    for (int32_t y = y0; y < y1; y++) {
        for (int32_t x = x0; x < x1; x++) {
            fb[(size_t)y * fb_w + (size_t)x] = color;
        }
    }
}

void x12_cpu_blend_view(uint32_t *fb, uint32_t fb_w, uint32_t fb_h,
                        const struct x12_view *view, const struct x12_bufref *ref,
                        uint32_t scale, const struct x12_rect *clip) {
    if (!ref->pixels) {
        return;
    }
    if (scale == 0) {
        scale = 256;
    }
    // intersection of the clip region with the view rectangle
    int32_t x0 = clip->x > view->x ? clip->x : view->x;
    int32_t y0 = clip->y > view->y ? clip->y : view->y;
    int32_t x1 = clip->x + (int32_t)clip->w < view->x + (int32_t)view->w
                     ? clip->x + (int32_t)clip->w
                     : view->x + (int32_t)view->w;
    int32_t y1 = clip->y + (int32_t)clip->h < view->y + (int32_t)view->h
                     ? clip->y + (int32_t)clip->h;
                     : view->y + (int32_t)view->h;
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > (int32_t)fb_w ? (int32_t)fb_w : x1;
    y1 = y1 > (int32_t)fb_h ? (int32_t)fb_h : y1;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    // Unscaled opaque buffers need no sampling or destination reads.
    // The wire pixels are little-endian BGRX, including when stride
    // or the start of the buffer is not aligned to a uint32_t.
    if (scale == 256 && ref->format == X12_FORMAT_XRGB8888) {
        uint32_t sx = (uint32_t)(x0 - view->x);
        uint32_t sy = (uint32_t)(y0 - view->y);
        if (sx >= ref->width || sy >= ref->height) {
            return;
        }
        uint32_t width = (uint32_t)(x1 - x0);
        uint32_t height = (uint32_t)(y1 - y0);
        if (width > ref->width - sx) {
            width = ref->width - sx;
        }
        if (height > ref->height - sy) {
            height = ref->height - sy;
        }
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t *src = ref->pixels + (size_t)(sy + y) * ref->stride +
                                 (size_t)sx * 4;
            uint32_t *dst = fb + (size_t)((uint32_t)y0 + y) * fb_w + x0;
            for (uint32_t x = 0; x < width; x++) {
                uint32_t pixel;
                memcpy(&pixel, src + (size_t)x * 4, sizeof pixel);
                dst[x] = pixel | 0xFF000000u;
            }
        }
        return;
    }

    for (int32_t y = y0; y < y1; y++) {
        // the buffer carries scale times the logical view, nearest
        // neighbour maps logical coords back to pixels
        uint32_t vy = (uint32_t)(y - view->y) * scale / 256;
        if (vy >= ref->height) {
            continue;
        }
        const uint8_t *row = ref->pixels + (size_t)ref->stride * vy;
        for (int32_t x = x0; x < x1; x++) {
            uint32_t vx = (uint32_t)(x - view->x) * scale / 256;
            if (vx >= ref->width) {
                continue;
            }
            uint32_t *dst = &fb[(size_t)y * fb_w + x];
            const uint8_t *sp = row + 4u * vx;
            if (ref->format != X12_FORMAT_ARGB8888) {
                // opaque buffer, straight copy of the color bytes
                *dst = (uint32_t)sp[0] | ((uint32_t)sp[1] << 8) |
                       ((uint32_t)sp[2] << 16) | 0xFF000000u;
                continue;
            }
            // premultiplied over: out = src + dst * (1 - src_alpha),
            // everything stays premultiplied and the framebuffer ends
            // opaque because the background underneath is opaque
            uint32_t sa = sp[3];
            uint32_t d = *dst;
            uint32_t inv = 255 - sa;
            uint32_t b = (uint32_t)sp[0] + (d & 0xFFu) * inv / 255;
            uint32_t g = (uint32_t)sp[1] + ((d >> 8) & 0xFFu) * inv / 255;
            uint32_t r = (uint32_t)sp[2] + ((d >> 16) & 0xFFu) * inv / 255;
            uint32_t a = sa + (d >> 24) * inv / 255;
            *dst = b | (g << 8) | (r << 16) | (a << 24);
        }
    }
}
