// SPDX-License-Identifier: MIT
// Drive real compositor passes with a memory output. Compare the entire
// retained framebuffer to a fresh bottom-up repaint after each change.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "compositor.h"
#include "cpu.h"
#include "gpu.h"
#include "windows.h"
#include "backend.h"
#include "frame.h"
#include "input.h"
#include "output.h"

static struct x12_conn client;
static const uint32_t *frame;
static unsigned area, regions;
static int no_output(int i, struct x12_out_info *o) { (void)i; (void)o; return 0; }
static void capture(const uint32_t *pixels, const struct x12_rect *r, int n) {
    frame = pixels;
    regions = n;
    area = 0;
    for (int i = 0; i < n; i++) area += r[i].w * r[i].h;
}
const struct x12_backend_ops x12_backend_headless = {
    .present = capture, .output_info = no_output, .host_cursor = 1
};
const struct x12_backend_ops *x12_backend = &x12_backend_headless;
uint64_t x12_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
void x12_input_pointer(int32_t *x, int32_t *y, struct x12_conn **c) {
    *x = *y = 0; *c = NULL;
}
void x12_frame_presented(struct x12_conn *c, uint32_t id, uint64_t ns,
                         uint32_t mask, int sync) {
    (void)c; (void)id; (void)ns; (void)mask; (void)sync;
}
void x12_output_present(int i, uint64_t t, uint32_t k, uint64_t ns) {
    (void)i; (void)t; (void)k; (void)ns;
}
void x12_frame_credit(struct x12_conn *c, uint32_t id) { (void)c; (void)id; }

static struct x12_surface_state *add(int x, int y, int w, int h,
                                     uint32_t *data, uint32_t format) {
    int id = x12_windows_count() + 1;
    assert(x12_objects_alloc(&client.objects, id, OBJ_SURFACE, NULL) == 0);
    struct x12_surface_state *s = &client.objects.slots[id].as.surface;
    s->has_current = 1;
    s->current_scale = 256;
    s->content_serial = id;
    s->current = (struct x12_bufref){.pixels = (uint8_t *)data, .width = w,
        .height = h, .stride = 4*w, .format = format, .dmabuf_fd = -1};
    assert(x12_windows_add(&client, id, x, y, w, h, 0) == id-1);
    return s;
}

enum { W = 113, H = 79 };
static void check(void) {
    uint32_t ref[W*H];
    struct x12_rect all = {0,0,W,H};
    x12_comp_pass(&client, 1);
    x12_cpu_fill(ref, W, H, &all, 0xff000000);
    for (int i = 0; i < x12_windows_count(); i++) {
        const struct x12_winview *v = x12_windows_at(i);
        struct x12_surface_state *s = &client.objects.slots[v->surface_id].as.surface;
        struct x12_view view = {v->x, v->y, s->current.width, s->current.height};
        x12_cpu_blend_view(ref, W, H, &view, &s->current, 256, &all);
    }
    assert(frame && !memcmp(frame, ref, sizeof ref));
}

static void exercise(void) {
    static uint32_t pixels[20][W*H];
    x12_windows_init();
    x12_objects_init(&client.objects);
    x12_comp_set_size(W, H);
    for (int i = 0; i < 20; i++)
        for (int j = 0; j < W*H; j++)
            pixels[i][j] = 0x80000000u | (i << 16) | (j & 0x7f7f);
    add(0,0,W,H,pixels[0],X12_FORMAT_XRGB8888);
    struct x12_surface_state *s = add(3,5,21,17,pixels[1],X12_FORMAT_XRGB8888);
    add(7,4,43,35,pixels[2],X12_FORMAT_ARGB8888);
    check();
    x12_windows_update(1,80,40,21,17);
    x12_windows_update(1,6,5,21,17);
    check();
    assert(regions == 1 && area == 24*17);
    s->content_serial = 100;
    pixels[1][0] = 0xff123456;
    s->n_current_damage = 3;
    s->current_damage[0] = (struct x12_rect){0,0,4,4};
    s->current_damage[1] = (struct x12_rect){6,0,4,4};
    s->current_damage[2] = (struct x12_rect){3,0,4,4};
    check();
    assert(regions == 1 && area == 40);
    // A pending acquire fence keeps the last frame on screen. Signalling
    // it must repaint even without a second client commit.
    int gate[2];
    assert(pipe(gate) == 0);
    s->has_frame = 1;
    s->fence = gate[0];
    s->content_serial = 101;
    pixels[1][0] = 0xffabcdef;
    s->n_current_damage = -1;
    assert(!x12_comp_pass(&client, 1));
    assert(x12_comp_wait_fd() == gate[0] && s->n_current_damage == -1);
    assert(write(gate[1], "x", 1) == 1);
    check();
    assert(x12_comp_wait_fd() == -1 && s->n_current_damage == 0);
    close(gate[0]);
    close(gate[1]);
    s->fence = -1;
    for (int i = 3; i < 20; i++)
        add(i*5, i*3, 5, 6, pixels[i], X12_FORMAT_XRGB8888);
    check();
    for (int i = 0; i < 80; i++) {
        x12_windows_update(1, (i*37)%140-21, (i*13)%100-17, 21, 17);
        if (i % 7 == 0) x12_windows_raise_toplevel(3);
        check();
    }
    // Shrinks without a role reconfigure: all 17 disjoint old borders
    // are discovered after the surface-damage collection loop.
    for (int i = 3; i < 20; i++) {
        int slot = x12_windows_find(&client, i+1);
        x12_windows_update(slot, (i%9)*11, (i/9)*12, 5, 6);
    }
    check();
    for (int i = 3; i < 20; i++) {
        struct x12_surface_state *layer = &client.objects.slots[i+1].as.surface;
        layer->current.width = 3;
        layer->content_serial++;
    }
    check();
    assert(regions == 1 && area == W*H);
    x12_comp_shutdown();
}

static void bench(void) {
    static uint32_t base[1920*1080], small[640*480];
    for (int i = 0; i < 640*480; i++) small[i] = 0x80403020;
    x12_windows_init();
    x12_comp_set_size(1920,1080);
    for (int i = 0; i < 4; i++) add(0,0,1920,1080,base,X12_FORMAT_XRGB8888);
    add(0,50,640,480,small,X12_FORMAT_ARGB8888);
    for (int j = 0; j < 6; j++) {
        uint64_t start = x12_now_ns();
        for (int i = 0; i < 60; i++) {
            x12_windows_update(4, i%2 ? 104 : 100, 50,640,480);
            assert(x12_comp_pass(&client,1));
        }
        if (j) printf("%.3f ms/pass, %u pixels\n", (x12_now_ns()-start)/60e6, area);
    }
    x12_comp_shutdown();
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1],"--bench")) { bench(); return 0; }
    exercise();
    puts("CPU compositor damage: PASS");
    if (x12_gpu_init(NULL)) {
        exercise();
        assert(x12_gpu_ready());
        x12_gpu_shutdown();
        puts("GL compositor damage: PASS");
    } else puts("GL compositor damage: SKIP");
    return 0;
}
