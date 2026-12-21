// SPDX-License-Identifier: MIT
#include <assert.h>
#include "hdr10.h"

static void checksum(uint8_t *p) {
    p[127]=0;
    for (int i=0;i<127;i++) p[127]-=p[i];
}
int main(void) {
    uint8_t e[256]={0,255,255,255,255,255,255,0,[126]=1,
        [128]=2,3,12,0,0xe3,5,128,0,0xe3,6,4,1};
    checksum(e); checksum(e+128);
    assert(hdr10_sink(e,sizeof e));
    for (unsigned i=0;i<256;i++) assert(!hdr10_sink(e,i));
    for (unsigned i=134;i<=139;i++) {
        if (i!=134 && i!=138 && i!=139) continue;
        uint8_t save=e[i];
        e[i]=0; checksum(e+128); assert(!hdr10_sink(e,sizeof e));
        e[i]=save; checksum(e+128);
    }
    e[255]^=1; assert(!hdr10_sink(e,sizeof e));
    e[130]=11; checksum(e+128); assert(!hdr10_sink(e,sizeof e));
    struct hdr10_lut l;
    hdr10_init(&l);
    assert(hdr10_pixel(&l,0)==0);
    unsigned last=0;
    for (unsigned i=0;i<256;i++) {
        unsigned p=hdr10_pixel(&l,i*0x010101);
        assert((p>>20)==(p&1023) && ((p>>10)&1023)==(p&1023));
        assert(!i || p>last);
        last=p;
    }
    assert((last&1023)==594);
    unsigned red=hdr10_pixel(&l,0xff0000);
    assert((red>>20)>((red>>10)&1023) && ((red>>10)&1023)>(red&1023));
}
