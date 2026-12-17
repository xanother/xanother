// Copyright (c) lezginskiy <xanother-x12@proton.me>
// Copyright (c) fluent1s (akemi) <m1st1kad3ad1y@gmail.com>
// SPDX-License-Identifier: MIT

#include "compositor.h"

#include <poll.h>
#include <fcntl.h>
#include <errno.h>
#include <linux/dma-buf.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend.h"
#include "cpu.h"
#include "region.h"
#include "frame.h"
#include "gpu.h"
#include "windows.h"
#include "input.h"
#include "output.h"
#include "x12_protocol.h"

// damage rect capacity of one pass, overflow means full repaint so a
// burst of small updates cannot drown the list
#define X12_FRAME_DAMAGE 16

static uint32_t *fb;
static uint32_t fb_w, fb_h;
static struct x12_rect frame_damage[X12_FRAME_DAMAGE];
static int n_frame_damage;
static int full_damage;
// the screen shows a scanned out frame the cpu fb never mirrored, the
// next composite repaints everything to get the mirror honest again
static int fb_stale;

// the gpu present pair: two scanout bos the folds land in, the backend
// flips the finished one straight to the screen
static int pres_fds[2] = { -1, -1 };
static uint32_t pres_strides[2];
static int pres_front_idx;
// A busy output may miss the last change before the desktop goes idle.
// The retained GPU canvas already contains the latest pixels for that head.
static uint32_t deferred_heads;
// A GBM submission can outlive the client connection. Keep only the
// immutable protocol tokens and output masks, never surface pointers.
static struct present_batch {
    uint64_t token[X12_MAX_VIEWS];
    uint32_t mask[X12_MAX_VIEWS];
    int count;
} submitted[2], split_submitted[X12_GPU_HEADS][2];
static uint64_t pres_generation;
static int mirror_stale;
enum output_path { PATH_UNKNOWN, PATH_CPU, PATH_READBACK, PATH_GBM, PATH_DIRECT };
static enum output_path last_path;

static void report_path(enum output_path next) {
    static const char *names[] = {"unknown", "CPU", "GL -> CPU readback",
                                  "GL -> GBM -> atomic KMS", "client direct scanout"};
    if (next != last_path) {
        fprintf(stderr, "x12-server: output path=%s (%s)\n", names[next],
                x12_backend == &x12_backend_headless ? "headless" :
                x12_backend->host_cursor ? "X11 window" : "KMS");
        last_path = next;
    }
}

void x12_comp_shutdown(void) {
    for (int i = 0; i < 2; ++i) {
        if (pres_fds[i] >= 0) {
            close(pres_fds[i]);
            pres_fds[i] = -1;
        }
    }
    x12_gpu_present_shutdown();
    free(fb);
    fb = NULL;
    fb_w = fb_h = 0;
    deferred_heads = 0;
}

void x12_comp_set_size(uint32_t w, uint32_t h) {
    x12_comp_shutdown();
    if (!w || !h || (uint64_t)w * h > (uint64_t)(SIZE_MAX / sizeof *fb)) {
        fprintf(stderr, "x12-server: canvas size %ux%u refused\n", w, h);
        ++pres_generation;
        mirror_stale = 0;
        last_path = PATH_UNKNOWN;
        x12_comp_full_damage();
        return;
    }
    fb_w = w;
    fb_h = h;
    ++pres_generation;
    mirror_stale = 0;
    last_path = PATH_UNKNOWN;
    if (x12_gpu_canvas(w,h) && x12_backend->present_gpu && !getenv("X12_READBACK")) {
        struct x12_rect crops[X12_GPU_HEADS]={0};
        int count=0;
        for (int i=0; i<X12_GPU_HEADS; i++) {
            struct x12_out_info o;
            if (!x12_backend->output_info || !x12_backend->output_info(i,&o) ||
                !o.width || !o.height) continue;
            crops[i]=(struct x12_rect){o.x,o.y,o.width,o.height};
            count++;
        }
        int separate=count>1 && !getenv("X12_SHARED_GBM");
        int ok=separate ? x12_gpu_setup_heads(crops,x12_backend->modifier_supported)
                        : x12_gpu_setup_checked(w,h,pres_fds,pres_strides,
                                                x12_backend->modifier_supported);
        if (!ok) fprintf(stderr,"x12-server: GBM unavailable, using GL readback\n");
    }
    x12_comp_full_damage();
}

void x12_comp_full_damage(void) {
    full_damage = 1;
}

static void damage_add(int64_t x, int64_t y, uint32_t w, uint32_t h) {
    if (full_damage || !w || !h || x >= fb_w || y >= fb_h ||
        x + w <= 0 || y + h <= 0) return;
    int64_t r = x + w, b = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (r > fb_w) r = fb_w;
    if (b > fb_h) b = fb_h;
    struct x12_rect a = {x, y, r-x, b-y};
    int count = merge_damage(frame_damage, n_frame_damage, X12_FRAME_DAMAGE, a);
    if (count < 0) full_damage = 1;
    else n_frame_damage = count;
}

// the logical rect of a surface on the canvas: the window stack owns
// the origin, the logical size comes from the buffer and its scale
static void surface_view(const struct x12_bufref *ref, uint32_t scale,
                         int32_t x, int32_t y, struct x12_view *view) {
    if (scale == 0) {
        scale = 256;
    }
    view->x = x;
    view->y = y;
    view->w = (uint32_t)((uint64_t)ref->width * 256 / scale);
    view->h = (uint32_t)((uint64_t)ref->height * 256 / scale);
}

// direct scanout sessions waiting for their feedback: the frame went
// to the screen through a flip, its present comes with the landing and
// its release credit waits for the replacing flip
#define X12_SCANOUT_SLOTS 4

struct scanout_wait {
    int used;
    struct x12_conn *c;
    uint32_t buffer_id;
    uint64_t token;
    int landed;
};

static struct scanout_wait so_wait[X12_SCANOUT_SLOTS];

// the pointer sprite: the hovered client's cursor surface drawn at the
// pointer minus the hotspot. backends that draw a host cursor get no
// sprite at all
static struct x12_view sprite_last;
static uint32_t sprite_last_sid;
static uint64_t sprite_last_serial;
static int sprite_drawn;

static int sprite_view(struct x12_view *view, struct x12_conn **owner,
                       uint32_t *sid) {
    if (x12_backend->host_cursor) {
        return 0;
    }
    int32_t px, py;
    struct x12_conn *cc;
    x12_input_pointer(&px, &py, &cc);
    if (!cc || !cc->cursor_surface_id) {
        return 0;
    }
    struct x12_object *o =
        x12_objects_get(&cc->objects, cc->cursor_surface_id);
    if (!o || o->kind != OBJ_SURFACE || !o->as.surface.has_current) {
        return 0;
    }
    surface_view(&o->as.surface.current, o->as.surface.current_scale,
                 px - cc->cursor_hot_x, py - cc->cursor_hot_y, view);
    *owner = cc;
    *sid = cc->cursor_surface_id;
    return 1;
}

// A borrowed descriptor, refreshed every pass before the next poll.
static int wait_fd = -1;
int x12_comp_wait_fd(void) { return wait_fd; }

static int acquired(struct x12_surface_state *s) {
    if (!s->has_frame || s->gpu_read || s->fence < 0)
        return 1;
    struct pollfd p = {.fd = s->fence, .events = POLLIN};
    if (poll(&p, 1, 0) == 1) {
        if (p.revents & POLLIN) return 1;
        if (p.revents & (POLLERR | POLLNVAL)) {
            // a dead descriptor never signals: waiting forever would
            // freeze every repaint of this surface behind a black frame
            static int warned;
            if (!warned) {
                fprintf(stderr, "x12-server: commit fence fd unusable, guard dropped\n");
                warned = 1;
            }
            close(s->fence);
            s->fence = -1;
            s->fence_since_ns = 0;
            return 1;
        }
        return 0;
    }
    // a fence that stays silent past the grace window is a driver lie:
    // the gpu work finished long ago or will never finish, either way
    // the only honest recovery is one possibly-torn frame instead of
    // a permanent black canvas
    int64_t now = x12_now_ns();
    if (!s->fence_since_ns) {
        s->fence_since_ns = now;
    } else if (now - s->fence_since_ns > 8000000000ll) {
        static int warned;
        if (!warned) {
            fprintf(stderr, "x12-server: commit fence never signaled, guard dropped\n");
            warned = 1;
        }
        close(s->fence);
        s->fence = -1;
        s->fence_since_ns = 0;
        return 1;
    }
    wait_fd = s->fence;
    return 0;
}

// Bracket CPU access to a mapped linear DMA-BUF, including GL uploads.
static int dma_cpu_access(const struct x12_bufref *r, int end) {
    if (r->dmabuf_fd < 0 || !r->pixels) return 1;
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_READ |
                                 (end ? DMA_BUF_SYNC_END : DMA_BUF_SYNC_START)};
    int rc;
    do {
        rc = ioctl(r->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
    return !rc || errno == ENOTTY;
}

static void guard_read(struct x12_surface_state *s, int fence) {
    if (!s || !s->has_frame || fence < 0 || s->scanned_out) return;
    int fd = fcntl(fence, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        x12_gpu_finish();
        return;
    }
    // Commands share one GL context, so this also covers previous reads.
    if (s->fence >= 0) close(s->fence);
    s->fence = fd;
    s->gpu_read = 1;
}

// one fullscreen opaque window 1:1 on the canvas, carrying a dma
// buffer whose fence has signaled: the frame goes to the screen without
// the composite pass. anything else falls through to compositing
static int try_scanout(struct x12_conn *c, struct x12_surface_state *s,
                       int have_sprite) {
    if (!x12_backend->scanout || have_sprite) {
        return 0;
    }
    if (x12_windows_count() != 1 || s->scanned_out) {
        return 0;
    }
    const struct x12_winview *v = x12_windows_at(0);
    // the window must cover exactly one live output 1:1, the flip goes
    // to that head
    int out = -1;
    struct x12_out_info oi;
    for (int i = 0; i < X12_OUTPUT_SLOTS; i++) {
        if (x12_backend->output_info(i, &oi) && v->x == oi.x &&
            v->y == oi.y && v->width == oi.width && v->height == oi.height) {
            out = i;
            break;
        }
    }
    if (out < 0) {
        return 0;
    }
    if (!s->has_current || s->current.dmabuf_fd < 0 ||
        s->current.width != oi.width || s->current.height != oi.height ||
        s->current.format != X12_FORMAT_XRGB8888) {
        return 0;
    }
    if (s->current_scale != X12_FIXED24P8_ONE || s->current_transform != 0) {
        return 0;
    }
    if (!acquired(s)) return 0;
    // A direct flip updates only one head. Do not leave stale windows
    // on other live outputs.
    for (int i = 0; i < X12_OUTPUT_SLOTS; i++) {
        struct x12_out_info other;
        if (i != out && x12_backend->output_info(i, &other)) return 0;
    }
    int slot = -1;
    for (int i = 0; i < X12_SCANOUT_SLOTS; i++) {
        if (!so_wait[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return 0;
    }
    struct x12_scanout_req req = {
        .dmabuf_fd = s->current.dmabuf_fd,
        .width = s->current.width,
        .height = s->current.height,
        .format = s->current.format,
        .stride = s->current.stride,
        .modifier = s->current.modifier,
        .out = out,
        .cookie = (uint32_t)slot,
    };
    if (!x12_backend->scanout(&req)) {
        return 0;
    }
    // the frame left through a flip: its retire gives the release
    // credit away to this session and the screen no longer mirrors
    // the cpu framebuffer, the next composite repaints everything
    report_path(PATH_DIRECT);
    s->scanned_out = 1;
    so_wait[slot].used = 1;
    so_wait[slot].c = c;
    so_wait[slot].buffer_id = s->current.object;
    so_wait[slot].token = s->token;
    so_wait[slot].landed = 0;
    // the screen went to the client buffer: whatever repaint the stack
    // owed is paid, the cpu mirror went stale in the same move
    full_damage = 0;
    fb_stale = 1;
    return 1;
}

// scanout progress from the backend, called once per loop round. the
// landing carries the scanout moment for the present feedback and the
// replacement hands the buffer its release credit back
void x12_comp_scanout_pump(void) {
    struct x12_present_event done;
    while (x12_backend->present_poll && x12_backend->present_poll(&done)) {
        if ((unsigned)done.slot >= 2 || (unsigned)done.out >= X12_OUTPUT_SLOTS) continue;
        uint32_t bit = 1u << done.out;
        // Equal slot numbers on independent heads can be in flight concurrently.
        struct present_batch *batch = x12_gpu_heads(0) && x12_backend->gpu_head_ready
            ? &split_submitted[done.out][done.slot] : &submitted[done.slot];
        for (int i=0; i<batch->count; i++) {
            if (!(batch->mask[i] & bit)) continue;
            batch->mask[i] &= ~bit;
            x12_output_present(done.out,batch->token[i],
                               X12_OUTPUT_PRESENT_KIND_FLIP,done.ts);
        }
    }
    if (!x12_backend->scanout_poll) {
        return;
    }
    struct x12_scanout_event ev;
    while (x12_backend->scanout_poll(&ev)) {
        if (ev.cookie >= X12_SCANOUT_SLOTS || !so_wait[ev.cookie].used) {
            continue;
        }
        struct scanout_wait *w = &so_wait[ev.cookie];
        if (ev.kind == X12_SCANOUT_LANDED) {
            w->landed = 1;
            x12_output_present(ev.out, w->token, X12_OUTPUT_PRESENT_KIND_FLIP,
                               ev.ts);
        } else if (ev.kind == X12_SCANOUT_REPLACED) {
            x12_frame_credit(w->c, w->buffer_id);
            w->used = 0;
        }
    }
}

// a dying connection drops its sessions, the kernel keeps the buffers
// alive under the flips but the credits go nowhere now
void x12_comp_scanout_drop(struct x12_conn *c) {
    for (int i = 0; i < X12_SCANOUT_SLOTS; i++) {
        if (so_wait[i].used && so_wait[i].c == c) {
            so_wait[i].used = 0;
        }
    }
}

// one bit per output whose screen showed pixels of this window in this
// pass: the window must overlap the output rect and the paint must
// reach both. an output that flipped without this window keeps its bit
// clear, its present never names frames it did not show
static uint32_t shown_mask(const struct x12_winview *v,
                           const struct x12_rect *rects, int n_rects) {
    uint32_t mask = 0;
    for (int oi = 0; oi < X12_OUTPUT_SLOTS; oi++) {
        struct x12_out_info o;
        if (!x12_backend->output_info(oi, &o)) {
            continue;
        }
        int64_t x0 = v->x > o.x ? v->x : o.x;
        int64_t y0 = v->y > o.y ? v->y : o.y;
        int64_t x1 = v->x + (int64_t)v->width;
        int64_t y1 = v->y + (int64_t)v->height;
        if (x1 > o.x + (int64_t)o.width) {
            x1 = o.x + (int64_t)o.width;
        }
        if (y1 > o.y + (int64_t)o.height) {
            y1 = o.y + (int64_t)o.height;
        }
        if (x1 <= x0 || y1 <= y0) {
            continue;
        }
        for (int k = 0; k < n_rects; k++) {
            int64_t rx1 = rects[k].x + (int64_t)rects[k].w;
            int64_t ry1 = rects[k].y + (int64_t)rects[k].h;
            if (rx1 > x0 && rects[k].x < x1 && ry1 > y0 &&
                rects[k].y < y1) {
                mask |= 1u << oi;
                break;
            }
        }
    }
    return mask;
}

int x12_comp_pass(struct x12_conn *conns, size_t n) {
    if (!fb_w || !fb_h) return 0;
    // The GBM path doesn't need a system-memory mirror. Allocate only
    // when CPU composition or a readback actually needs pixels.
    if (!fb && !x12_gpu_ready()) {
        fb = calloc((size_t)fb_w * fb_h, sizeof *fb);
        if (!fb) return 0;
        full_damage = 1;
    }
    wait_fd = -1;
    // Never expose a partially acquired desktop while a cursor update
    // or an unrelated repaint arrives. Leave the damage queued.
    if (x12_windows_count() == 1) {
        const struct x12_winview *v = x12_windows_at(0);
        struct x12_object *obj = x12_objects_get(&v->client->objects, v->surface_id);
        if (obj && obj->kind == OBJ_SURFACE && obj->as.surface.has_current &&
            !acquired(&obj->as.surface)) return 0;
    }
    n_frame_damage = 0;
    if (x12_windows_take_dirty(damage_add)) full_damage = 1;
    // the sprite moves with the pointer and repaints with the frames,
    // the union of the old and the new rect is the cost of one move
    struct x12_view sview = {0};
    struct x12_conn *sconn = 0;
    uint32_t ssid = 0;
    int have_sprite = sprite_view(&sview, &sconn, &ssid);
    // the sprite surface can die between the view snapshot and this
    // read, the object lookup answers null and the kind guard keeps a
    // recycled slot from dereferencing as a surface
    struct x12_object *sobj = have_sprite ?
        x12_objects_get(&sconn->objects, ssid) : NULL;
    struct x12_surface_state *cursor =
        sobj && sobj->kind == OBJ_SURFACE ? &sobj->as.surface : NULL;
    if (!cursor || !acquired(cursor)) have_sprite = 0;
    if (x12_backend->cursor) {
        if (have_sprite && cursor->current_scale == 256 && !cursor->current_transform &&
            cursor->current.format == X12_FORMAT_ARGB8888 && cursor->current.pixels &&
            cursor->current.dmabuf_fd < 0 &&
            x12_backend->cursor(sview.x, sview.y, sview.w, sview.h,
                                cursor->current.pixels, cursor->current.stride,
                                cursor->content_serial)) {
            have_sprite = 0;
        } else {
            x12_backend->cursor(0, 0, 0, 0, NULL, 0, 0);
        }
    }
    if (have_sprite != sprite_drawn ||
        (have_sprite && (sview.x != sprite_last.x ||
                         sview.y != sprite_last.y ||
                         sview.w != sprite_last.w ||
                         sview.h != sprite_last.h ||
                         cursor->content_serial != sprite_last_serial ||
                         ssid != sprite_last_sid))) {
        if (sprite_drawn) {
            damage_add(sprite_last.x, sprite_last.y, sprite_last.w,
                       sprite_last.h);
        }
        if (have_sprite) {
            damage_add(sview.x, sview.y, sview.w, sview.h);
        }
    }
    // direct scanout: a single fullscreen dma frame with fresh damage
    // skips the composite pass and flips to the screen on its own. the
    // attempt runs before the collect loop eats the damage
    if (x12_windows_count() == 1) {
        const struct x12_winview *sv = x12_windows_at(0);
        struct x12_object *so =
            x12_objects_get(&sv->client->objects, sv->surface_id);
        if (so && so->kind == OBJ_SURFACE && so->as.surface.n_current_damage &&
            try_scanout(sv->client, &so->as.surface, have_sprite)) {
            // the surface damage was the point of this pass, consume it
            // exactly like the collect loop would have
            so->as.surface.n_current_damage = 0;
            sprite_last = sview;
            sprite_last_sid = ssid;
            sprite_drawn = have_sprite;
            return 1;
        }
    }

    // collect: every surface gives up its damage to this pass, the
    // compositor is the only consumer so nothing accumulates twice
    for (size_t i = 0; i < n; i++) {
        struct x12_conn *c = &conns[i];
        if (c->fd < 0) {
            continue;
        }
        for (uint32_t id = 1; id < X12_MAX_OBJECTS; id++) {
            struct x12_object *o = x12_objects_get(&c->objects, id);
            if (!o || o->kind != OBJ_SURFACE) {
                continue;
            }
            struct x12_surface_state *s = &o->as.surface;
            if (s->n_retire && s->retire[0].gpu_read && wait_fd < 0)
                wait_fd = s->retire[0].fence;
            if (s->has_current && !acquired(s)) {
                s->n_current_damage = -1;
                continue;
            }
            if (s->n_current_damage == 0) {
                continue;
            }
            int vi = x12_windows_find(c, id);
            if (!s->has_current || vi < 0) {
                // the cursor sprite is roleless on purpose, its damage
                // maps onto the sprite rect instead of the window stack
                if (have_sprite && c == sconn && id == ssid) {
                    if (s->n_current_damage < 0) {
                        damage_add(sview.x, sview.y, sview.w, sview.h);
                    } else {
                        for (int k = 0; k < s->n_current_damage; k++) {
                            const struct x12_rect *d = &s->current_damage[k];
                            damage_add(sview.x + (int64_t)d->x, sview.y + (int64_t)d->y,
                                       d->w, d->h);
                        }
                    }
                }
                // nothing else on screen for this surface, roleless
                // never composites and the map or unmap path already
                // forced any repaint the stack needed
                s->n_current_damage = 0;
                continue;
            }
            const struct x12_winview *v = x12_windows_at(vi);
            if (s->n_current_damage < 0) {
                damage_add(v->x, v->y, v->width, v->height);
            } else {
                for (int k = 0; k < s->n_current_damage; k++) {
                    const struct x12_rect *d = &s->current_damage[k];
                    // damage is in surface logical coordinates, the view
                    // origin maps it onto the canvas
                    damage_add(v->x + (int64_t)d->x, v->y + (int64_t)d->y, d->w, d->h);
                }
            }
            s->n_current_damage = 0;
        }
    }

    struct x12_rect clip = { .x = 0, .y = 0, .w = fb_w, .h = fb_h };

    // repaint: background first, then the window stack bottom to top,
    // the array order is the z order the role machine maintains. the
    // gpu path walks the same order on its canvas and pulls the rows
    // the damage covers back into the cpu framebuffer afterwards, so
    // the rest of the pipeline sees the same bytes either way
    int gpu = x12_gpu_ready();
    int nw = x12_windows_count();
    struct layer {
        struct x12_surface_state *surface;
        struct x12_view view;
        uint32_t texture;
        int tried;
        struct pieces visible;
    } layers[X12_MAX_VIEWS];
    uint32_t cursor_tex = gpu && have_sprite ? x12_gpu_import(&cursor->current) : 0;
    if (have_sprite && !cursor_tex && !dma_cpu_access(&cursor->current, 0))
        have_sprite = 0;
    int count = 0;
    for (int i = 0; i < nw; i++) {
        const struct x12_winview *v = x12_windows_at(i);
        struct x12_object *o = x12_objects_get(&v->client->objects, v->surface_id);
        if (!o || o->kind != OBJ_SURFACE) continue;
        struct x12_surface_state *s = &o->as.surface;
        if (!s->has_current || !acquired(s)) continue;
        layers[count].texture = 0;
        layers[count].tried = 0;
        layers[count].surface = s;
        surface_view(&s->current, s->current_scale, v->x, v->y, &layers[count].view);
        count++;
    }
    // layer geometry drift the window stack did not report: the union
    // of what each layer painted last pass and what it paints now is
    // damage too, the exposed borders belong to no surface damage. a
    // client that commits a smaller or larger frame without
    // acknowledging the configure, a scale flip or a dropped resize
    // changes the drawn borders while the winview keeps its old
    // geometry, and the stale border region never enters the damage of
    // the new frame - the old frame edges stay on screen next to the
    // new ones, the duplicated window frames
    static struct x12_view painted[X12_MAX_VIEWS];
    static struct x12_surface_state *painted_surf[X12_MAX_VIEWS];
    static int n_painted;
    if (!full_damage) {
        for (int i = 0; i < count; i++) {
            const struct x12_view *p = i < n_painted ? &painted[i] : 0;
            const struct x12_view *n = &layers[i].view;
            // the slot tracks one surface: a stack reshuffle moves
            // surfaces between indices, a pointer mismatch means the
            // entry is not this layer's last paint and says nothing
            if (!p || !p->w || !p->h || painted_surf[i] != layers[i].surface)
                continue;
            if (p->x == n->x && p->y == n->y && p->w == n->w && p->h == n->h)
                continue;
            damage_add(p->x, p->y, p->w, p->h);
            damage_add(n->x, n->y, n->w, n->h);
        }
    }
    // A flip event can be the only wakeup after a menu disappears. Only
    // resubmit a skipped head once its other buffer becomes writable.
    uint32_t retry = 0;
    if (deferred_heads && x12_backend->gpu_head_ready) {
        for (int h = 0; h < X12_GPU_HEADS; h++) {
            if ((deferred_heads & (1u << h)) && x12_backend->gpu_head_ready(h, NULL))
                retry |= 1u << h;
        }
    }
    if (!full_damage && !n_frame_damage && !retry) {
        if (have_sprite && !cursor_tex) dma_cpu_access(&cursor->current, 1);
        x12_gpu_drop_import(cursor_tex);
        return 0;
    }
    // a stale fb widens the paint to everything, the screen stopped
    // mirroring the cpu framebuffer while the scanout owned it
    int paint_all = full_damage || fb_stale;
    const struct x12_rect *rects = paint_all ? &clip : frame_damage;
    int n_rects = paint_all ? 1 : n_frame_damage;
    for (int k = 0; k < n_rects; k++) {
        struct pieces open = {.n = 1, .r = {rects[k]}};
        // Resolve coverage top down, then preserve normal blending order.
        for (int i = count - 1; i >= 0; i--) {
            struct layer *l = &layers[i];
            struct x12_view v = l->view;
            struct x12_rect bounds = {v.x, v.y, v.w, v.h};
            struct pieces *p = &l->visible;
            p->n = 0;
            for (int j = 0; j < open.n; j++) {
                if (intersect(open.r[j], bounds, &p->r[p->n])) p->n++;
            }
            if (!p->n) continue;
            const struct x12_bufref *r = &l->surface->current;
            if (!l->tried) {
                l->tried = 1;
                if (gpu) l->texture = x12_gpu_import(r);
                if (!l->texture && (!r->pixels || !dma_cpu_access(r, 0))) {
                    static int warned;
                    if (!warned) fprintf(stderr, "x12-server: no usable composition path for buffer\n");
                    warned = 1;
                    l->tried = -1;
                }
            }
            if (l->tried < 0) { p->n = 0; continue; }
            if (r->format == X12_FORMAT_XRGB8888)
                occlude(&open, bounds);
        }
        if (gpu && open.n) x12_gpu_fill(open.r, open.n);
        if (!gpu) {
            for (int j = 0; j < open.n; j++)
                x12_cpu_fill(fb, fb_w, fb_h, &open.r[j], 0xFF000000u);
        }
        for (int i = 0; i < count; i++) {
            struct layer *l = &layers[i];
            struct pieces *p = &l->visible;
            if (!p->n) continue;
            struct x12_surface_state *s = l->surface;
            if (gpu) {
                x12_gpu_draw_source(&l->view, &s->current, s->current_scale,
                                     p->r, p->n, s->content_serial, l->texture);
            } else {
                for (int j = 0; j < p->n; j++)
                    x12_cpu_blend_view(fb, fb_w, fb_h, &l->view, &s->current,
                                       s->current_scale, &p->r[j]);
            }
        }
        if (have_sprite) {
            if (gpu)
                x12_gpu_draw_source(&sview, &cursor->current, cursor->current_scale,
                                    &rects[k], 1, cursor->content_serial, cursor_tex);
            else
                x12_cpu_blend_view(fb, fb_w, fb_h, &sview, &cursor->current,
                                   cursor->current_scale, &rects[k]);
        }
    }
    for (int i = 0; i < count; i++) {
        if (layers[i].texture) x12_gpu_drop_import(layers[i].texture);
        else if (layers[i].tried == 1) dma_cpu_access(&layers[i].surface->current, 1);
    }
    if (have_sprite && !cursor_tex) dma_cpu_access(&cursor->current, 1);
    x12_gpu_drop_import(cursor_tex);
    for (int i = 0; i < count; i++) {
        painted[i] = layers[i].view;
        painted_surf[i] = layers[i].surface;
    }
    n_painted = count;
    full_damage = 0;
    fb_stale = 0;
    sprite_last = sview;
    sprite_last_sid = ssid;
    sprite_drawn = have_sprite;
    sprite_last_serial = have_sprite ? cursor->content_serial : 0;

    // the direct path first: flip the gpu folded frame to the screen
    // when the backend takes it, the cpu mirror and the cpu present are
    // skipped entirely and only the fallback pays for the round trip
    int atomic_armed = 0;
    int split_slots[X12_GPU_HEADS];
    memset(split_slots, -1, sizeof split_slots);
    int split_armed = 0;
    if (gpu && (pres_fds[0] >= 0 || x12_gpu_heads(0)) && x12_backend->present_gpu) {
        int fence = -1;
        int async = x12_backend->can_fence && x12_backend->can_fence();
        if (x12_gpu_heads(0) && x12_backend->gpu_head_ready) {
            // split present: every head folds into its own free slot and
            // flips at its own refresh, a monitor mid flip is skipped and
            // catches up on the pass after its flip lands
            const struct x12_gpu_frame *heads = x12_gpu_heads(0);
            int armed_heads = 0;
            for (int h = 0; h < X12_GPU_HEADS; h++) {
                split_slots[h] = -1;
                if (!heads[h].width) continue;
                struct x12_rect bounds = {heads[h].origin_x, heads[h].origin_y,
                                          heads[h].width, heads[h].height}, overlap;
                for (int k = 0; k < n_rects; k++) {
                    if (intersect(bounds, rects[k], &overlap)) {
                        deferred_heads |= 1u << h;
                        break;
                    }
                }
                if (!(deferred_heads & (1u << h))) continue;
                int hs;
                if (x12_backend->gpu_head_ready(h, &hs)) {
                    split_slots[h] = hs;
                    armed_heads++;
                }
            }
            // No changed head is free. Do not switch to CPU scanout while
            // a flip is outstanding. Protect reads until the canvas is ready.
            if (!armed_heads && deferred_heads && !retry) {
                int other_ready = 0;
                for (int h = 0; h < X12_GPU_HEADS; h++)
                    if (heads[h].width && x12_backend->gpu_head_ready(h, NULL)) other_ready = 1;
                if (other_ready) {
                    x12_gpu_finish();
                    return 1;
                }
            }
            uint32_t accepted_heads = 0;
            struct x12_gpu_frame drawn_heads[X12_GPU_HEADS];
            if (armed_heads &&
                x12_gpu_copy_fenced_heads(split_slots, drawn_heads, async ? &fence : NULL)) {
                struct x12_gpu_frame frame = {
                    .heads = drawn_heads,
                    .presented_heads = &accepted_heads,
                    .dmabuf_fd = -1,
                    .width = fb_w,
                    .height = fb_h,
                    .generation = pres_generation,
                    .fence_fd = fence,
                    .slot = -1,
                };
                if (x12_backend->present_gpu(&frame, rects, n_rects)) {
                    atomic_armed = 1;
                    split_armed = 1;
                    deferred_heads &= ~accepted_heads;
                    for (int h = 0; h < X12_GPU_HEADS; h++) {
                        if (!(accepted_heads & (1u << h))) split_slots[h] = -1;
                        if (split_slots[h] >= 0) {
                            split_submitted[h][split_slots[h]].count = 0;
                        }
                    }
                    for (int i = 0; i < count; i++)
                        if (layers[i].texture) guard_read(layers[i].surface, fence);
                    if (cursor_tex) guard_read(cursor, fence);
                }
            }
            if (fence >= 0) close(fence);
        } else {
        int back = 1 - pres_front_idx;
        if ((!x12_backend->gpu_slot_ready || x12_backend->gpu_slot_ready(back, pres_generation)) &&
            x12_gpu_copy_fenced(back, async ? &fence : NULL)) {
            struct x12_gpu_frame frame = {
                .heads = x12_gpu_heads(back),
                .dmabuf_fd = pres_fds[back],
                .width = fb_w,
                .height = fb_h,
                .format = x12_gpu_present_format(back),
                .generation = pres_generation,
                .stride = pres_strides[back],
                .modifier = x12_gpu_present_modifier(back),
                .fence_fd = fence,
                .slot = back,
            };
            if (x12_backend->present_gpu(&frame, rects, n_rects)) {
                atomic_armed = 1;
                pres_front_idx = back;
                submitted[back].count = 0;
                for (int i = 0; i < count; i++)
                    if (layers[i].texture) guard_read(layers[i].surface, fence);
                if (cursor_tex) guard_read(cursor, fence);
            }
            if (fence >= 0) close(fence);
        }
        }
    }
    if (atomic_armed) {
        report_path(PATH_GBM);
        free(fb);
        fb = NULL;
        mirror_stale = 1;
    } else {
        report_path(gpu ? PATH_READBACK : PATH_CPU);
        deferred_heads = 0;
        int refresh_all = gpu && (mirror_stale || !fb);
        if (!fb) {
            fb = calloc((size_t)fb_w * fb_h, sizeof *fb);
            if (!fb) {
                x12_gpu_finish();
                full_damage = 1;
                return 0;
            }
        }
        if (refresh_all) {
            // The CPU mirror missed the last atomic frames.
            x12_gpu_readback_band((uint8_t *)fb, fb_w * 4, 0, fb_h);
            mirror_stale = 0;
        } else if (gpu) {
            for (int k = 0; k < n_rects; k++)
                x12_gpu_readback_rect((uint8_t *)fb, fb_w * 4, &rects[k]);
        }
        // The first legacy frame after GBM must refresh every head.
        x12_backend->present(fb, refresh_all ? &clip : rects, refresh_all ? 1 : n_rects);
    }
    // every surface the pass showed takes the moment the display picks
    // the frame up, one bit per output whose screen carried its pixels.
    // a surface the paint never touched stays silent, no present lies
    uint64_t shown = x12_now_ns();
    for (int i = 0; i < nw; i++) {
        const struct x12_winview *v = x12_windows_at(i);
        struct x12_object *o = x12_objects_get(&v->client->objects, v->surface_id);
        if (!o || o->kind != OBJ_SURFACE || !acquired(&o->as.surface)) continue;
        uint32_t outs = shown_mask(v, rects, n_rects);
        if (split_armed && retry) outs |= retry & shown_mask(v, &clip, 1);
        struct x12_surface_state *s = &o->as.surface;
        if (atomic_armed && x12_backend->present_poll && s->has_frame &&
            s->has_current && !s->shown) {
            uint32_t fresh = outs & ~s->shown_outs;
            if (split_armed) {
                // per head slots: the token rides the slot the head
                // actually flipped, the landing retires it per output
                for (int h = 0; fresh && h < X12_GPU_HEADS; h++) {
                    if (split_slots[h] < 0) continue;
                    uint32_t bit = 1u << h;
                    if (!(fresh & bit)) continue;
                    if (split_submitted[h][split_slots[h]].count >= X12_MAX_VIEWS) continue;
                    int k = split_submitted[h][split_slots[h]].count++;
                    split_submitted[h][split_slots[h]].token[k] = s->token;
                    split_submitted[h][split_slots[h]].mask[k] = bit;
                    s->shown_outs |= bit;
                    fresh &= ~bit;
                }
            } else if (fresh && submitted[pres_front_idx].count < X12_MAX_VIEWS) {
                int k = submitted[pres_front_idx].count++;
                submitted[pres_front_idx].token[k] = s->token;
                submitted[pres_front_idx].mask[k] = fresh;
                s->shown_outs |= fresh;
            }
        } else if (outs) {
            x12_frame_presented(v->client, v->surface_id, shown, outs,
                                x12_backend == &x12_backend_headless || x12_backend->host_cursor);
        }
    }
    return 1;
}
