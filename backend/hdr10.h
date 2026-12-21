// SPDX-License-Identifier: MIT
#ifndef X12_HDR10_H
#define X12_HDR10_H
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <string.h>

// Require CTA BT.2020 RGB, PQ and Static Metadata Type 1 on this sink.
static int hdr10_sink(const uint8_t *e, size_t n) {
    if (!e || n < 128 || memcmp(e,"\0\xff\xff\xff\xff\xff\xff\0",8) ||
        n / 128 <= e[126]) return 0;
    int pq = 0, rgb = 0;
    for (unsigned k = 0; k <= e[126]; k++) {
        const uint8_t *p = e + 128*k;
        unsigned sum = 0;
        for (int j = 0; j < 128; j++) sum += p[j];
        if (sum & 255) return 0;
        if (!k || p[0] != 2 || p[1] < 3 || !p[2]) continue;
        if (p[2] < 4 || p[2] > 127) return 0;
        for (unsigned j = 4; j < p[2];) {
            unsigned tag = p[j++], len = tag & 31;
            if (j + len > p[2]) return 0;
            if ((tag >> 5) == 7 && len >= 3) {
                if (p[j] == 5 && (p[j+1] & 128)) rgb = 1;
                if (p[j] == 6 && (p[j+1] & 4) && (p[j+2] & 1)) pq = 1;
            }
            j += len;
        }
    }
    return pq && rgb;
}

// Full-range sRGB desktop, 203 cd/m² diffuse white (BT.2408).
// Linear-light matrix uses Q16 coefficients with exact neutral sums.
struct hdr10_lut { uint32_t linear[256]; uint16_t pq[65536]; };
static void hdr10_init(struct hdr10_lut *lut) {
    for (int i=0;i<256;i++) {
        double x = i/255.;
        lut->linear[i] = lround(65535*(x<=0.04045 ? x/12.92 : pow((x+.055)/1.055,2.4)));
    }
    for (int i=0;i<=65535;i++) {
        double x=pow(i*(203./65535/10000),2610./16384);
        lut->pq[i]=lround(1023*pow((3424./4096+2413./128*x)/(1+2392./128*x),2523./32));
    }
}
static uint32_t hdr10_pixel(const struct hdr10_lut *l, uint32_t p) {
    uint32_t r=l->linear[(p>>16)&255],g=l->linear[(p>>8)&255],b=l->linear[p&255];
    return (uint32_t)l->pq[(41118*r+21580*g+2838*b+32768)>>16]<<20 |
           (uint32_t)l->pq[(4528*r+60263*g+745*b+32768)>>16]<<10 |
           l->pq[(1074*r+5768*g+58694*b+32768)>>16];
}
#endif
