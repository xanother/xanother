// SPDX-License-Identifier: MIT
// Full-frame cached opaque composition, including a synchronous completion.
// No display, swapchain, upload or scanout in the timed region.
#include "gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <assert.h>
enum { W=1280,H=720 };
static uint32_t src[W*H], out[W*H];
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return t.tv_sec*1e3+t.tv_nsec/1e6;
}
int main(void) {
    if (!x12_gpu_init(NULL) || !x12_gpu_canvas(W,H)) return 77;
    for (unsigned i=0;i<W*H;i++) src[i]=i|0xff000000u;
    struct x12_view v={.w=W,.h=H};
    struct x12_rect r={0,0,W,H};
    struct x12_bufref b={.width=W,.height=H,.format=X12_FORMAT_XRGB8888,
        .dmabuf_fd=-1,.pixels=(uint8_t*)src,.stride=W*4};
    for (int i=0;i<60;i++) {
        double start=now();
        assert(x12_gpu_blend_cached(&v,&b,256,&r,1,1));
        x12_gpu_finish();
        double elapsed=now()-start;
        if (i>=10) printf("%.6f\n",elapsed);
    }
    x12_gpu_readback((uint8_t *)out,W*4);
    for (unsigned i=0;i<W*H;i++) assert(src[i]==out[i]);
    assert(x12_gpu_unorm_probe((uint8_t *)out,W*4));
    for (unsigned i=0;i<W*H;i++) assert(src[i]==out[i]);
    x12_gpu_shutdown();
}
