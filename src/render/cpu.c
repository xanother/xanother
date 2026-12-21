// Copyright (c) lezginskiy <xanother-x12@proton.me>
// Copyright (c) fluent1s (akemi) <m1st1kad3ad1y@gmail.com>
// SPDX-License-Identifier: MIT

#include "cpu.h"

#include <string.h>
#include <math.h>

// SDR fallback for PQ windows. Decode ST 2084, transform to linear sRGB,
// compress highlights with a shared gain, then apply the sRGB transfer.
static uint32_t pq_sdr(const uint8_t *p) {
    static float linear[1024];
    static uint8_t srgb[4097];
    if (!srgb[4096]) {
        for (int i=0;i<1024;i++) {
            double v=pow(i/1023.,32./2523);
            linear[i]=10000*pow(fmax(v-3424./4096,0)/(2413./128-2392./128*v),16384./2610);
        }
        for (int i=0;i<=4096;i++) {
            double v=i/4096.;
            srgb[i]=lround(255*(v<=.0031308 ? 12.92*v : 1.055*pow(v,1/2.4)-.055));
        }
    }
    uint32_t word;
    memcpy(&word,p,4);
    float r=linear[word>>20&1023], g=linear[word>>10&1023], b=linear[word&1023];
    float c[]={1.66049f*r-.58764f*g-.07285f*b,
              -.12455f*r+1.1329f*g-.00835f*b,
              -.01815f*r-.10058f*g+1.11873f*b};
    float peak=fmaxf(0,fmaxf(c[0],fmaxf(c[1],c[2])));
    float gain=4096*1.1f/(100+peak);
    uint32_t result=255;
    for (int i=0;i<3;i++) {
        int idx=(int)(c[i]*gain+.5f);
        result=(result<<8)|srgb[idx<0 ? 0 : idx>4096 ? 4096 : idx];
    }
    return result;
}

#if defined(__SSE2__) && !defined(X12_NO_SIMD)
#include <emmintrin.h>

// rb and ga contain two independent 16-bit lanes per pixel. For
// 0 <= t <= 65025, floor(t/255) == ((t+1)*257) >> 16.
static inline __m128i over_pair(__m128i src, __m128i dst, __m128i inv) {
    __m128i t = _mm_mullo_epi16(dst, inv);
    t = _mm_mulhi_epu16(_mm_add_epi16(t, _mm_set1_epi16(1)), _mm_set1_epi16(257));
    return _mm_add_epi16(src, t);
}

static inline void over_four(uint32_t *dst, const uint8_t *src) {
    __m128i s = _mm_loadu_si128((const __m128i *)src);
    __m128i d = _mm_loadu_si128((const __m128i *)dst);
    __m128i mask = _mm_set1_epi32(0x00ff00ff);
    __m128i a = _mm_srli_epi32(s, 24);
    __m128i inv = _mm_xor_si128(mask, _mm_or_si128(a, _mm_slli_epi32(a, 16)));
    __m128i rb = over_pair(_mm_and_si128(s, mask), _mm_and_si128(d, mask), inv);
    __m128i ga = over_pair(_mm_and_si128(_mm_srli_epi32(s, 8), mask),
                           _mm_and_si128(_mm_srli_epi32(d, 8), mask), inv);
    _mm_storeu_si128((__m128i *)dst, _mm_or_si128(rb, _mm_slli_epi32(ga, 8)));
}
#if defined(__x86_64__) && !defined(X12_NO_AVX2) && (defined(__GNUC__) || defined(__clang__))
#define X12_AVX2 1
#include <immintrin.h>
// rb and ga contain two independent 16-bit lanes per pixel. For
// 0 <= t <= 65025, floor(t/255) == ((t+1)*257) >> 16.
__attribute__((target("avx2")))
static inline __m256i over_pair8(__m256i src, __m256i dst, __m256i inv) {
    __m256i t = _mm256_mullo_epi16(dst, inv);
    t = _mm256_mulhi_epu16(_mm256_add_epi16(t, _mm256_set1_epi16(1)), _mm256_set1_epi16(257));
    return _mm256_add_epi16(src, t);
}

__attribute__((target("avx2")))
static uint32_t blend_row(uint32_t *dst, const uint8_t *src, uint32_t count, int opaque) {
    uint32_t i = 0;
    for (; count - i >= 8; i += 8, dst += 8, src += 32) {
        __m256i s = _mm256_loadu_si256((const __m256i *)src);
        if (opaque) {
            _mm256_storeu_si256((__m256i *)dst, _mm256_or_si256(s, _mm256_set1_epi32(-16777216)));
            continue;
        }
        __m256i d = _mm256_loadu_si256((const __m256i *)dst);
        __m256i mask = _mm256_set1_epi32(0x00ff00ff);
        __m256i a = _mm256_srli_epi32(s, 24);
        __m256i inv = _mm256_xor_si256(mask, _mm256_or_si256(a, _mm256_slli_epi32(a, 16)));
        __m256i rb = over_pair8(_mm256_and_si256(s, mask), _mm256_and_si256(d, mask), inv);
        __m256i ga = over_pair8(_mm256_and_si256(_mm256_srli_epi32(s, 8), mask),
                               _mm256_and_si256(_mm256_srli_epi32(d, 8), mask), inv);
        _mm256_storeu_si256((__m256i *)dst, _mm256_or_si256(rb, _mm256_slli_epi32(ga, 8)));
    }
    return i;
}
#endif
#endif

void x12_cpu_fill(uint32_t *fb, uint32_t fb_w, uint32_t fb_h,
                  const struct x12_rect *r, uint32_t color) {
    // clip to the framebuffer, a negative origin must not wrap around
    // into a huge unsigned index and land outside the buffer
    int64_t x0 = r->x < 0 ? 0 : r->x;
    int64_t y0 = r->y < 0 ? 0 : r->y;
    int64_t x1 = (int64_t)r->x + r->w;
    int64_t y1 = (int64_t)r->y + r->h;
    if (x1 > fb_w) x1 = fb_w;
    if (y1 > fb_h) y1 = fb_h;
    for (int64_t y = y0; y < y1; y++) {
        for (int64_t x = x0; x < x1; x++) {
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
    int64_t x1 = (int64_t)clip->x + clip->w, y1 = (int64_t)clip->y + clip->h;
    if (x1 > (int64_t)view->x + view->w) x1 = (int64_t)view->x + view->w;
    if (y1 > (int64_t)view->y + view->h) y1 = (int64_t)view->y + view->h;
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > (int32_t)fb_w ? (int32_t)fb_w : x1;
    y1 = y1 > (int32_t)fb_h ? (int32_t)fb_h : y1;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

#ifdef X12_AVX2
    int avx = __builtin_cpu_supports("avx2");
#endif
    // Unscaled opaque buffers need no sampling or destination reads.
    // The wire pixels are little-endian BGRX, including when stride
    // or the start of the buffer is not aligned to a uint32_t.
    if (scale == 256 && ref->format == X12_FORMAT_XRGB8888) {
        uint32_t sx = (uint32_t)((int64_t)x0 - view->x);
        uint32_t sy = (uint32_t)((int64_t)y0 - view->y);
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
            uint32_t x = 0;
#ifdef X12_AVX2
            if (avx && width >= 8) x = blend_row(dst, src, width, 1);
#endif
            for (; x < width; x++) {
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
        uint64_t vy = (uint64_t)((int64_t)y - view->y) * scale / 256;
        if (vy >= ref->height) {
            continue;
        }
        const uint8_t *row = ref->pixels + (size_t)ref->stride * vy;
        int32_t x = x0;
#if defined(__SSE2__) && !defined(X12_NO_SIMD)
        if (scale == 256 && ref->format == X12_FORMAT_ARGB8888) {
            int64_t end = (int64_t)view->x + ref->width;
            if (end > x1) end = x1;
#ifdef X12_AVX2
            if (avx && end - x >= 8)
                x += blend_row(fb + (size_t)y * fb_w + x, row + (size_t)((int64_t)x - view->x) * 4,
                               (uint32_t)(end - x), 0);
#endif
            for (; x <= end - 4; x += 4)
                over_four(fb + (size_t)y * fb_w + x, row + (size_t)((int64_t)x - view->x) * 4);
        }
#endif
        for (; x < x1; x++) {
            uint64_t vx = (uint64_t)((int64_t)x - view->x) * scale / 256;
            if (vx >= ref->width) {
                continue;
            }
            uint32_t *dst = &fb[(size_t)y * fb_w + x];
            const uint8_t *sp = row + 4u * vx;
            if (ref->format == X12_FORMAT_PQ10) {
                *dst=pq_sdr(sp);
                continue;
            }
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
