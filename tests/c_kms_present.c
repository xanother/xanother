// SPDX-License-Identifier: MIT
// Build real atomic requests, intercept commits before they reach a device.
#include <assert.h>
#define drmModeObjectGetProperties fake_properties
#define drmModeGetProperty fake_prop
#define drmModeAtomicCommit test_commit
#define drmModeMoveCursor test_move
#define drmModeSetCursor test_cursor
#define drmIoctl mock_ioctl
#define drmModeAddFB mock_add
#define drmModeRmFB mock_rm
#define drmModeGetConnectorCurrent fake_current_connector
#define drmModeCreatePropertyBlob fake_mode_blob
#define drmModeDestroyPropertyBlob fake_drop_blob
#define drmModeAtomicAddProperty record_property
#include "../src/backend/backend_kms.c"
#undef drmModeAtomicAddProperty
extern int drmModeAtomicAddProperty(drmModeAtomicReqPtr,uint32_t,uint32_t,uint64_t);
static uint64_t props[2][7];
int record_property(drmModeAtomicReqPtr req,uint32_t obj,uint32_t id,uint64_t val) {
    if ((obj==20 || obj==21) && id<7) props[obj-20][id]=val;
    return drmModeAtomicAddProperty(req,obj,id,val);
}

static int fail_step, handles, framebuffers;
int mock_ioctl(int fd, unsigned long op, void *arg) {
    (void)fd;
    if (op==DRM_IOCTL_MODE_CREATE_DUMB) {
        struct drm_mode_create_dumb *d=arg;
        d->handle=99; d->pitch=d->width*4; d->size=d->pitch*d->height; handles++;
    } else if (op==DRM_IOCTL_MODE_DESTROY_DUMB) handles--;
    else if (op==DRM_IOCTL_MODE_MAP_DUMB && fail_step==2) return -1;
    return 0;
}
int mock_add(int fd,uint32_t w,uint32_t h,uint8_t depth,uint8_t bpp,
             uint32_t pitch,uint32_t handle,uint32_t *fb) {
    (void)fd; (void)w; (void)h; (void)depth; (void)bpp; (void)pitch; (void)handle;
    if (fail_step==1) return -1;
    *fb=41; framebuffers++;
    return 0;
}
int mock_rm(int fd,uint32_t id) {
    (void)fd;
    if (id==41) framebuffers--;
    return 0;
}

static int commits, refuse, sets, moves, capable, vrr, mode_tests, modesets;
static int live_modeset_test;
static const char *mode_properties[] = {
    "CRTC_ID", "ACTIVE", "MODE_ID", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"
};
static const drmModeModeInfo display_modes[] = {
    {.hdisplay=1280,.vdisplay=720,.htotal=1650,.vtotal=750,.clock=74250},
    {.hdisplay=1280,.vdisplay=720,.htotal=1650,.vtotal=750,.clock=148500},
    {.hdisplay=1920,.vdisplay=1080,.htotal=2200,.vtotal=1125,.clock=148500},
};

drmModeConnector *fake_current_connector(int fd, uint32_t id) {
    assert(fd == card_fd && id == 16);
    drmModeConnector *conn = calloc(1, sizeof *conn);
    conn->connection = DRM_MODE_CONNECTED;
    conn->count_modes = sizeof display_modes / sizeof display_modes[0];
    conn->modes = malloc(sizeof display_modes);
    memcpy(conn->modes, display_modes, sizeof display_modes);
    return conn;
}

int fake_mode_blob(int fd, const void *data, size_t bytes, uint32_t *id) {
    assert(fd == card_fd && data && bytes == sizeof(drmModeModeInfo));
    *id = 70;
    return 0;
}

int fake_drop_blob(int fd, uint32_t id) {
    assert(fd == card_fd && id == 70);
    return 0;
}

drmModeObjectPropertiesPtr fake_properties(int fd, uint32_t obj, uint32_t type) {
    (void)fd; (void)obj;
    drmModeObjectPropertiesPtr p = calloc(1, sizeof *p);
    p->count_props = live_modeset_test ? 7 : 1;
    p->props = calloc(p->count_props, sizeof *p->props);
    p->prop_values = calloc(p->count_props, sizeof *p->prop_values);
    if (live_modeset_test) {
        for (unsigned i = 0; i < p->count_props; i++) p->props[i] = 100+i;
        return p;
    }
    p->props[0] = type == DRM_MODE_OBJECT_CRTC ? 11 : 12;
    p->prop_values[0] = type == DRM_MODE_OBJECT_CRTC ? vrr : capable;
    return p;
}
drmModePropertyPtr fake_prop(int fd, uint32_t id) {
    (void)fd;
    drmModePropertyPtr p = calloc(1, sizeof *p);
    p->prop_id = id;
    strcpy(p->name, id >= 100 ? mode_properties[id-100] :
           id == 11 ? "VRR_ENABLED" : "vrr_capable");
    return p;
}
int test_commit(int fd, const drmModeAtomicReqPtr rq, uint32_t flags, void *tag) {
    assert(fd == card_fd && rq);
    if (flags & DRM_MODE_ATOMIC_ALLOW_MODESET) {
        assert(!tag);
        if (flags & DRM_MODE_ATOMIC_TEST_ONLY) {
            mode_tests++;
            return refuse ? -1 : 0;
        }
        modesets++;
        return 0;
    }
    commits++;
    if (flags == DRM_MODE_ATOMIC_TEST_ONLY) {
        assert(!tag);
        return refuse ? -1 : 0;
    }
    if (!flags && !tag) { vrr = !vrr; return 0; }
    assert(tag && (flags & DRM_MODE_PAGE_FLIP_EVENT) && (flags & DRM_MODE_ATOMIC_NONBLOCK));
    return 0;
}
int test_move(int fd, uint32_t id, int x, int y) {
    assert(fd == -1 && id == 10 && x == 5 + moves && y == 7);
    moves++;
    return 0;
}
int test_cursor(int fd, uint32_t id, uint32_t bo, uint32_t w, uint32_t h) {
    assert(fd == -1 && id == 10);
    if (!sets) assert(bo == 31 && w == 4 && h == 4);
    else assert(!bo && !w && !h);
    sets++;
    return 0;
}
#include "escape.h"
static void check_copy(void) {
    uint32_t fb[16*8] = {0}, maps[2][10*6] = {{0}};
    struct output out = {.x=8, .y=2, .mode={.hdisplay=8, .vdisplay=6}};
    for (int j=0; j<2; ++j)
        out.slot[j] = (struct dumb_bo){.map=maps[j], .pitch=40, .right=8, .bottom=6};
    size_t copied = 0;
    for (unsigned i=0; i<1000; i++) {
        unsigned idx = i%2, x = (i*3)%8, y = (i/3)%6;
        fb[(2+y)*16 + 8+x] = i+1;
        struct x12_rect r = {.x=8+x, .y=2+y, .w=1, .h=1};
        assert(mark_output(&out, &r, 1));
        copied += copy_slot(&out, idx, fb, 16);
        for (unsigned row=0; row<6; row++) {
            assert(!memcmp(maps[idx]+row*10, fb+(row+2)*16+8, 32));
            assert(!maps[idx][row*10+8]);
        }
    }
    assert(copied < 1000*8*6*4);
    struct x12_rect edge = {.x=-10, .y=-20, .w=18, .h=30};
    assert(!mark_output(&out, &edge, 1));
    edge.w++;
    assert(mark_output(&out, &edge, 1));
    assert(copy_slot(&out, 1, fb, 16) == 24);
    printf("6.1 copy: %zu / 192000 bytes, 1000 frames exact\n", copied);
}

static void check_modeset(void) {
    card_fd = memfd_create("kms test buffers", MFD_CLOEXEC);
    assert(card_fd >= 0 && !ftruncate(card_fd, 1920*1080*4));
    atomic_ok = live_modeset_test = 1;
    n_out_slots = 1;
    outs[0] = (struct output){.live=1, .conn_id=16, .plane_id=20, .crtc_id=10,
                              .mode=display_modes[0], .pending=-1};
    pl_props.fb_id=1; pl_props.crtc_id=2; pl_props.src_x=3; pl_props.src_y=4;
    pl_props.src_w=5; pl_props.src_h=6;
    struct x12_monitor_mode modes[4];
    assert(kms_output_modes(0, modes, 4) == 3 && modes[1].refresh_millihz == 120000);
    struct x12_output_event ev;
    struct x12_out_info output;
    struct x12_monitor_request req = {.mode=modes[1]};
    req.mode.refresh_millihz++;
    assert(!kms_configure_output(&req) && !mode_tests);
    req.mode = modes[1];
    refuse = 1;
    assert(!kms_configure_output(&req) && mode_tests == 1 && !modesets);
    assert(!handles && !framebuffers && !kms_output_poll(&ev));
    assert(kms_output_info(0, &output) && output.refresh_millihz == 60000);
    refuse = 0;
    assert(kms_configure_output(&req) && mode_tests == 2 && modesets == 1);
    assert(kms_output_info(0, &output) && output.refresh_millihz == 120000);
    assert(kms_output_poll(&ev) && ev.kind == X12_OUTPUT_CHANGED);
    req.mode = modes[2];
    req.x = 1280;
    assert(kms_configure_output(&req));
    assert(kms_output_info(0, &output) && output.width == 1920 && output.x == 1280);
    req.mode = (struct x12_monitor_mode){0};
    assert(kms_configure_output(&req));
    assert(kms_output_info(0, &output) && !output.width && !handles && !framebuffers);
    req.mode = modes[0];
    req.x = 0;
    assert(kms_configure_output(&req) && kms_output_info(0, &output) && output.width == 1280);
    for (int i = 0; i < 2; i++) dumb_free(card_fd, &outs[0].slot[i]);
    close(card_fd);
    card_fd = -1;
    memset(outs, 0, sizeof outs);
    n_out_slots = out_evq_n = atomic_ok = live_modeset_test = 0;
    puts("KMS mode changes: PASS (reject, change refresh and resolution, disable and re-enable)");
}

int main(void) {
    for (int h = 0; h < X12_GPU_HEADS; h++) {
        pres_head_pending[h] = pres_head_front[h] = -1;
        pres_head_tag[h].slot = -1;
    }
    for (fail_step=1; fail_step<=3; ++fail_step) {
        struct dumb_bo b={0};
        // With fd=-1, step 3 reaches the actual failing mmap.
        assert(dumb_alloc(-1,&b,16,16)<0);
        assert(!handles && !framebuffers && !b.map && !b.handle && !b.fb_id);
    }
    check_modeset();
    check_copy();
    drmModeModeInfo modes[4] = {{.hdisplay=3440,.vdisplay=1440,.htotal=4000,
                                 .vtotal=1500,.clock=600000}};
    for (int j=1; j<4; j++) modes[j]=modes[0];
    modes[1].clock=990000;
    modes[2].clock=1200000; modes[2].hdisplay=1920;
    modes[3].clock=1250000; modes[3].flags=DRM_MODE_FLAG_INTERLACE;
    drmModeConnector test_conn={.modes=modes,.count_modes=4};
    assert(fastest_mode(&test_conn).clock == 990000);
    modes[2].hdisplay=3440;
    assert(fastest_mode(&test_conn).clock == 1200000);
    struct x12_escape chord = {0};
    assert(!x12_escape_key(&chord, KEY_LEFTCTRL, 1));
    assert(!x12_escape_key(&chord, KEY_RIGHTALT, 1));
    assert(!x12_escape_key(&chord, KEY_BACKSPACE, 1));
    assert(!x12_escape_key(&chord, KEY_LEFTSHIFT, 1));
    assert(x12_escape_key(&chord, KEY_BACKSPACE, 1));
    assert(!x12_escape_key(&chord, KEY_LEFTCTRL, 0));
    assert(!x12_escape_key(&chord, KEY_BACKSPACE, 1));
    repaint_after_resume = 1;
    assert(kms_repaint() && !kms_repaint());
    uint32_t w, h;
    n_out_slots = 2;
    x12_kms_bbox(&w, &h);
    assert(!w && !h);
    outs[0].live = outs[1].live = 1;
    outs[0].mode.hdisplay = outs[1].x = 3440;
    outs[0].mode.vdisplay = 1440;
    outs[1].mode.hdisplay = 1920;
    outs[1].mode.vdisplay = 1080;
    x12_kms_bbox(&w, &h);
    assert(w == 5360 && h == 1440);
    memset(outs, 0, sizeof outs);
    n_out_slots = 0;
    assert(!kms_frame_wait_ms());
    pres_pending = 1;
    assert(kms_frame_wait_ms() > 0);
    pres_pending = -1;
    assert(!kms_frame_wait_ms());
    atomic_ok = 1;
    n_out_slots = 1;
    struct output *o = &outs[0];
    o->mode.hdisplay = 640;
    o->mode.vdisplay = 480;
    o->live = 1;
    o->pending = 1;
    waiting_since = now_ns() - 1500000000ull;
    assert(kms_frame_wait_ms() > 0 && flip_slow && o->front == 0 && o->pending == 1);
    flip_handler(-1, 0, 0, 0, o);
    assert(!kms_frame_wait_ms() && !flip_slow && o->front == 1 && o->pending == -1);
    pres_front = -1;
    o->plane_id = 20;
    o->crtc_id = 10;
    pl_props.fb_id = 1; pl_props.crtc_id = 2;
    pl_props.src_x = 3; pl_props.src_y = 4;
    pl_props.src_w = 5; pl_props.src_h = 6;
    assert(!kms_can_fence());
    o->in_fence = 7;
    assert(kms_can_fence());
    refuse = 1;
    assert(direct_flip(o, 9, so) && commits == 1);
    refuse = 0;
    assert(!direct_flip(o, 9, so) && commits == 3);
    assert(kms_set_vrr(0, 1) != 0 && commits == 3);
    capable = 1;
    refuse = 1;
    assert(kms_set_vrr(0, 1) != 0 && !vrr && !o->vrr_saved);
    refuse = 0;
    assert(!kms_set_vrr(0, 1) && vrr && o->vrr_saved);
    vrr_restore(o);
    assert(!vrr && !o->vrr_saved);
    pl_props.src_x = 3; pl_props.src_y = 4;
    pl_props.src_w = 5; pl_props.src_h = 6;
    pres_fb[0] = 42;
    pres_generation[0] = 77;
    struct x12_gpu_frame f = {.generation=77, .width=5360, .height=1440, .slot=0, .fence_fd=-1};
    int before = commits;
    refuse = 1;
    errno = EINVAL;
    assert(!kms_present_gpu(&f, NULL, 0) && commits == before+1 && !pres_tested[0]);
    refuse = 0;
    failed_generation = 0;
    assert(kms_present_gpu(&f, NULL, 0) && commits == before+3 && pres_tested[0]);
    pres_pending = -1;
    assert(kms_present_gpu(&f, NULL, 0) && commits == before+4);
    pres_pending = -1;
    n_out_slots = 2;
    outs[1] = *o;
    outs[1].x = o->mode.hdisplay = 3440;
    o->mode.vdisplay = 1440;
    outs[1].mode.hdisplay = 1920;
    outs[1].mode.vdisplay = 1080;
    outs[1].plane_id = 21;
    assert(!kms_present_gpu(&f,NULL,0)); // duplicate CRTC
    outs[1].crtc_id = 11;
    f.width = 5359;
    assert(!kms_present_gpu(&f,NULL,0));
    f.width = 5360;
    assert(!kms_present_gpu(&f,NULL,0)); // no CRTC event support
    crtc_events = 1;
    pres_tested[0] = 0;
    assert(kms_present_gpu(&f,NULL,0));
    void *cookie = (void *)pres_tag.cookie;
    struct so_fb old[2] = {{.in_use=1,.cookie=33},{.in_use=1,.cookie=34}};
    so_front[0]=&old[0];
    so_front[1]=&old[1];
    flip_handler2(-1,1,1,5000,11,cookie);
    flip_handler2(-1,1,1,5000,11,cookie);
    flip_handler2(-1,1,1,5500,99,cookie);
    flip_handler2(-1,1,1,6000,10,(void *)(pres_tag.cookie-2));
    assert(pres_pending == 0 && pres_tag.left == 1);
    assert(so_front[0] == &old[0] && old[0].in_use && !so_front[1] && !old[1].in_use);
    struct x12_present_event landed;
    assert(kms_present_poll(&landed) && landed.out == 1 && landed.ts == 1005000000ull);
    assert(!kms_present_poll(&landed));
    flip_handler2(-1,1,1,6061,10,cookie);
    assert(pres_pending == -1 && pres_front == 0);
    assert(!so_front[0] && !old[0].in_use);
    assert(kms_present_poll(&landed) && landed.out == 0 && landed.ts == 1006061000ull);
    assert(!kms_present_gpu(&f,NULL,0));
    assert(!kms_present_poll(&landed));
    pres_front = -1;
    pres_pending = -1;
    // split present: per head commits, every monitor flips on its own
    struct x12_gpu_frame parts[X12_GPU_HEADS] = {
        {.width=3440,.height=1440,.dmabuf_fd=9,.slot=0},
        {.width=1920,.height=1080,.origin_x=3440,.dmabuf_fd=10,.slot=0}
    };
    uint32_t accepted = 0;
    f.presented_heads = &accepted;
    f.heads=parts;
    pres_fb[2]=43;
    pres_generation[2]=77;
    assert(kms_present_gpu(&f,NULL,0) == 2);
    assert(accepted == 3);
    accepted = 0;
    assert(props[0][1]==42 && props[1][1]==43);
    for (int i=0;i<2;i++) {
        assert(props[i][3]==0 && props[i][4]==0);
        assert(props[i][5]==((uint64_t)parts[i].width<<16));
        assert(props[i][6]==((uint64_t)parts[i].height<<16));
    }
    assert(pres_head_pending[0]==0 && pres_head_pending[1]==0);
    assert(kms_frame_wait_ms() > 0); // every head mid flip stalls the pass
    // head 1 lands alone: its flip retires and its next slot frees up
    flip_handler2(-1,1,1,5000,11,(void *)pres_head_tag[1].cookie);
    assert(pres_head_pending[1]==-1 && pres_head_front[1]==0);
    assert(pres_head_pending[0]==0);
    assert(kms_present_poll(&landed) && landed.out==1 && landed.slot==0);
    // one head mid flip must not pace the composition, the pass runs
    assert(!kms_frame_wait_ms());
    int hs = -1;
    assert(kms_gpu_head_ready(1,&hs) && hs==1);
    assert(!kms_gpu_head_ready(0,&hs));
    // the next present arms the free head only, slot 1 this time
    parts[1].slot = 1;
    pres_fb[3]=44;
    pres_generation[3]=77;
    int before_split = commits;
    // one TEST_ONLY for the fresh slot plus the flip itself
    assert(kms_present_gpu(&f,NULL,0) == 1 && commits == before_split+2);
    assert(accepted == 2);
    assert(props[1][1]==44 && pres_head_pending[1]==1 && pres_head_pending[0]==0);
    // both flips land, the fronts follow each head independently
    flip_handler2(-1,1,1,5010,11,(void *)pres_head_tag[1].cookie);
    flip_handler2(-1,1,1,5020,10,(void *)pres_head_tag[0].cookie);
    assert(pres_head_pending[0]==-1 && pres_head_pending[1]==-1);
    assert(pres_head_front[0]==0 && pres_head_front[1]==1);
    assert(kms_present_poll(&landed) && landed.out==1 && landed.slot==1);
    assert(kms_present_poll(&landed) && landed.out==0 && landed.slot==0);
    assert(!kms_present_poll(&landed));
    hs = -1;
    assert(kms_gpu_head_ready(0,&hs) && hs==1);
    assert(kms_gpu_head_ready(1,&hs) && hs==0);
    assert(!kms_frame_wait_ms()); // nobody busy, the pass runs
    f.heads=NULL;
    pres_fb[2]=pres_fb[3]=0;
    puts("split present: PASS per head flips, fronts and events");
    n_out_slots = 1;
    o->mode.hdisplay = 640;
    o->mode.vdisplay = 480;
    pres_fb[0] = 0;
    unsetenv("X12_SW_CURSOR");
    uint32_t data[16], pixel = 0xff102030;
    pointer_plane.w = pointer_plane.h = 4;
    pointer_plane.bo[1] = (struct dumb_bo){.map=data, .pitch=16, .handle=31, .size=sizeof data};
    assert(kms_cursor(5,7,1,1,(uint8_t *)&pixel,4,1));
    assert(data[0] == pixel && !data[1] && !data[15]);
    assert(kms_cursor(6,7,1,1,(uint8_t *)&pixel,4,1));
    assert(sets == 1 && moves == 2);
    assert(!kms_cursor(0,0,5,1,(uint8_t *)&pixel,20,1));
    cursor_hide();
    assert(sets == 2);
    n_out_slots = 2;
    outs[0].live = outs[1].live = 1;
    outs[0].crtc_id = 10;
    outs[1].crtc_id = 11;
    fps.enabled = 1;
    fps_flip(10, 100);
    fps_flip(11, 100);
    fps_flip(10, 95);
    fps_flip(11, 120);
    assert(fps.head[0].frames == 1 && fps.head[1].frames == 2);
    assert(fps.head[1].sum_ns == 20 && !fps.head[0].sum_ns);
    puts("KMS present: PASS (mock commits, VRR and cursor)");
}
