// SPDX-License-Identifier: MIT
#include <assert.h>
#include "../src/backend/backend_kms.c"
int drmModePageFlip(int fd, uint32_t crtc, uint32_t fb_id, uint32_t flags, void *data) {
    (void)fd; (void)crtc;
    assert(fb_id==9 && flags==DRM_MODE_PAGE_FLIP_EVENT && data==outs);
    return 0;
}
static void check_pq_flip(void) {
    uint32_t pixels[]={0,0x12345678,0,0x2fffffffu,0x00100200,0};
    static uint32_t dst[8];
    memset(dst, 0, sizeof dst);
    struct x12_bufref src={.format=X12_FORMAT_PQ10,.width=2,.height=2,
        .stride=12,.pixels=(const uint8_t *)pixels,.dmabuf_fd=-1};
    n_out_slots=1;
    outs[0].live=1;
    outs[0].mode.hdisplay=outs[0].mode.vdisplay=2;
    outs[0].pending=-1;
    outs[0].slot[1]=(struct dumb_bo){.map=dst,.pitch=16,.fb_id=9};
    assert(!kms_present_pq(&src));
    hdr_blob[0]=1;
    assert(kms_present_pq(&src));
    assert(dst[1]==pixels[1] && dst[4]==pixels[3] && dst[5]==pixels[4]);
    assert(!dst[2] && !dst[3] && !kms_present_pq(&src));
    assert(outs[0].slot[0].right==2 && outs[0].slot[1].bottom==2);
}
int main(void) {
    drmModeModeInfo modes[4] = {0};
    drmModeConnector connector = {0};
    connector.modes = modes;
    connector.count_modes = 4;
    modes[0].hdisplay = 640; modes[0].vdisplay = 480;
    modes[0].clock = 25175; modes[0].htotal = 800; modes[0].vtotal = 525;
    modes[1].hdisplay = 1920; modes[1].vdisplay = 1080;
    modes[1].clock = 148500; modes[1].htotal = 2200; modes[1].vtotal = 1125;
    modes[1].type = DRM_MODE_TYPE_PREFERRED;
    modes[2] = modes[1]; modes[2].clock = 297000; modes[2].type = 0;
    modes[3] = modes[2]; modes[3].clock = 400000; modes[3].flags = DRM_MODE_FLAG_INTERLACE;
    assert(preferred_mode(&connector).hdisplay == 1920);
    assert(fastest_mode(&connector).clock == 297000);
    modes[1].type = 0;
    assert(preferred_mode(&connector).hdisplay == 640);
    assert(fastest_mode(&connector).hdisplay == 640);
    pres_pending = 0;
    waiting_since = now_ns();
    assert(kms_frame_wait_ms() == 100);
    waiting_since = now_ns() - 2000000000ull;
    assert(kms_frame_wait_ms() == 500 && pres_pending == 0);
    waiting_since = now_ns() - 6000000000ull;
    assert(kms_frame_wait_ms() == 1000 && pres_pending == 0);
    pres_pending = -1;
    assert(kms_frame_wait_ms() == 0);
    check_pq_flip();
    return 0;
}
