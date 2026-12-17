// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include "cpu.h"

int main(void) {
    uint32_t fb[9]={0},pixel=0xff112233;
    struct x12_view view={0,0,3,3};
    struct x12_rect clip={0,0,3,3};
    struct x12_bufref ref={.pixels=(uint8_t *)&pixel,.format=X12_FORMAT_XRGB8888,
                          .width=1,.height=1,.stride=4};
    x12_cpu_blend_view(fb,3,3,&view,&ref,0x80000000u,&clip);
    assert(fb[0]==pixel && !fb[2] && !fb[6] && !fb[8]);
    puts("CPU scaling: PASS (large scale clipped to source bounds)");
}
