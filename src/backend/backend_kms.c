// Copyright (c) lezginskiy <xanother-x12@proton.me>
// Copyright (c) fluent1s (akemi) <m1st1kad3ad1y@gmail.com>
// SPDX-License-Identifier: MIT

// kms backend: drives real screens over dumb buffer chains, one chain
// per output. every present copies the composited canvas into the next
// slot of the outputs the damage touched and queues a page flip per
// output, the flip completion event lands the frame and frees the slot.
// the canvas is the staging area, the chains keep the scanout safe
// while the compositor redraws

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <poll.h>
#include <time.h>
#include <glob.h>

#include <libudev.h>

#include <drm_fourcc.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "backend.h"
#include "output.h"
#include "seat.h"
#include "source.h"

// one dumb buffer of the chain: dumb buffers map through the drm fd
// itself so a display only driver like vkms works without any gl stack
struct dumb_bo {
    uint32_t handle;
    uint32_t fb_id;
    uint32_t pitch;
    uint64_t size;
    void *map;
    // Local half-open bounds of all changes since this slot was copied.
    uint32_t left, top, right, bottom;
};

// a client buffer imported for direct scanout: the gem handle lives on
// this device, the fb wraps it and the flip takes it straight to the
// screen. the flip event names the slot so the progress reporting can
// tell landed and replaced apart
struct so_fb {
    uint32_t magic;  // flip event tag, tells the two flip kinds apart
    int in_use;
    int queued;
    int out;  // output the buffer scans out on
    uint32_t fb_id;
    uint32_t handle;
    uint32_t cookie;
};

// one physical head: its connector, its crtc and its own dumb chain.
// a down head keeps its slot, the neighbours never move
struct output {
    uint32_t magic;  // flip event tag
    int live;
    int disabled;
    uint32_t conn_id, crtc_id;
    uint32_t in_fence;
    int vrr_saved, vrr_original;
    int crtc_idx;      // position in the drm resource list
    uint32_t plane_id; // primary plane feeding the crtc, 0 = legacy only
    drmModeModeInfo mode;
    int32_t x, y;  // position on the global canvas
    uint32_t mm_w, mm_h;
    char name[32];

    struct dumb_bo slot[2];
    int front;    // slot on screen
    int pending;  // slot queued for the next flip, -1 = none
};

static int output_active(const struct output *o) {
    return o->live && !o->disabled;
}

#define FLIP_MAGIC_OUT 0x4f555450u
#define FLIP_MAGIC_SO 0x5343414eu
// a flip event for the gpu present pair, the tag names its kind
#define FLIP_MAGIC_PRES 0x50524553u

// more heads split the screen into n tiles, the choice stops at eight
#define X12_OUT_MAX 8

static int card_fd = -1;
static struct x12_seat *seat;
static int seat_paused;
static int max_heads = X12_OUT_MAX;
static int hdr_wanted;
// Count completed flips per CRTC, including shared atomic commits.
struct pacing {
    uint64_t last_ts, min_ns, max_ns, sum_ns;
    uint32_t frames;
};
static struct {
    int enabled;
    uint64_t span_start;
    struct pacing head[X12_OUT_MAX];
} fps;

static void fps_report(void);
static uint64_t now_ns(void);
// the ppm watch sits next to the real screen when a path was named,
// the nameless fallback keeps pixels for the test tools
static char ppm_path[512];
static drmEventContext evctx;

static void recheck_connectors(void);
static struct output outs[X12_OUT_MAX];
static int n_out_slots;
static uint32_t used_crtcs[32];
static int n_used_crtcs;

static struct so_fb so[2];
static struct so_fb *so_front[X12_OUT_MAX];
static struct x12_scanout_event so_evq[8];
static int so_evq_n;

// the gpu present pair: atomic flips armed when the driver takes them,
// the two frame slots mirror the two scanout bos the compositor folds
// into
static int atomic_ok;
static int crtc_events;
static void probe_crtc_events(void) {
    uint64_t cap = 0;
    crtc_events = !drmGetCap(card_fd, DRM_CAP_CRTC_IN_VBLANK_EVENT, &cap) && cap;
    if (!crtc_events)
        fprintf(stderr,"kms: no CRTC event identifiers, multi-output uses readback\n");
}
static uint32_t pres_fb[2*X12_GPU_HEADS];
static int pres_tested[2*X12_GPU_HEADS];
static uint64_t pres_generation[2*X12_GPU_HEADS];
static uint64_t failed_generation;
static int pres_front = -1, pres_pending = -1;
// split present: per head flip state, a monitor mid flip keeps scanning
// its frame while the others follow their own refresh
static int pres_head_pending[X12_GPU_HEADS]; // slot in flight, -1 idle
static int pres_head_front[X12_GPU_HEADS];   // slot on screen, -1 none
static struct pres_head_tag {
    uint32_t magic;
    int slot, head;
    uintptr_t cookie;
} pres_head_tag[X12_GPU_HEADS];
static uintptr_t pres_cookie;
// the gpu present watchdog: a flip the kernel never reports wedges the
// whole gbm path (the slots never reopen, every later present returns
// "busy" and the compositor keeps painting a canvas nobody shows).
// past the grace window the backend retires the gbm path for the
// session and the compositor walks down to the gl readback, which
// always ends in a dumb-buffer flip the screen takes
static int pres_disabled;
static int64_t pres_stuck_since_ns;
static int flip_logged, flip_slow;
static uint64_t waiting_since;
static int repaint_after_resume;
static void flip_landed(const char *path) {
    waiting_since = 0;
    pres_stuck_since_ns = 0;
    if (!flip_logged || flip_slow)
        fprintf(stderr, "kms: %s flip confirmed (%s)\n",
                flip_slow ? "delayed" : "first", path);
    flip_logged = 1;
    flip_slow = 0;
}
static struct pres_tag {
    uint32_t magic;
    int slot;
    int left;
    uint32_t mask, crtc[X12_OUT_MAX];
    uintptr_t cookie;
} pres_tag;
static struct x12_present_event pres_evq[2*X12_OUT_MAX];
static int pres_evq_n;
// cached property ids of the primary plane, looked up once per device
static struct {
    uint32_t fb_id, crtc_id, src_x, src_y, src_w, src_h;
} pl_props;

// hotplug: udev watches the drm subsystem, the kernel fd carries no in
// band message when a cable moves
static struct udev *udev_ctx;
static struct udev_monitor *udev_mon;
static struct x12_output_event out_evq[8];
static int out_evq_n;

static void push_out_event(int kind, int out) {
    if (out_evq_n < (int)(sizeof out_evq / sizeof out_evq[0])) {
        out_evq[out_evq_n].kind = kind;
        out_evq[out_evq_n].out = out;
        out_evq_n++;
    }
}

// one flip landing feeds the pacing counters, the delta between two
// landings is one frame interval on that head
static void fps_flip(uint32_t crtc, uint64_t ts) {
    if (!fps.enabled || !crtc) return;
    for (int i = 0; i < n_out_slots; ++i) {
        if (!output_active(&outs[i]) || outs[i].crtc_id != crtc) continue;
        struct pacing *p = &fps.head[i];
        if (ts <= p->last_ts) return;
        if (p->last_ts) {
            uint64_t d = ts - p->last_ts;
            if (!p->min_ns || d < p->min_ns) p->min_ns = d;
            if (d > p->max_ns) p->max_ns = d;
            p->sum_ns += d;
        }
        p->last_ts = ts;
        p->frames++;
        return;
    }
}

static void fps_report(void) {
    uint64_t now = now_ns();
    if (!fps.enabled || !fps.span_start || now <= fps.span_start) return;
    double secs = (now - fps.span_start) / 1e9;
    for (int i = 0; i < n_out_slots; ++i) {
        struct pacing *p = &fps.head[i];
        if (!p->frames) continue;
        double avg = p->frames > 1 ? p->sum_ns / (p->frames - 1) / 1e6 : 0;
        fprintf(stderr, "kms backend: %s %u flips in %.1fs (%.1f fps), "
                "interval min %.2fms avg %.2fms max %.2fms\n",
                outs[i].name, p->frames, secs, p->frames / secs,
                p->min_ns / 1e6, avg, p->max_ns / 1e6);
    }
}

// static HDR output metadata: the blob arms every head that exposes
// HDR_OUTPUT_METADATA with the static description of a bt.2020 pq
// panel. the enums the metadata needs are spelled out locally so the
// build does not grow a kernel header dependency
#ifndef HDMI_STATIC_METADATA_TYPE1
#define HDMI_STATIC_METADATA_TYPE1 1
#endif
#ifndef HDMI_EOTF_SMPTE_ST2084
#define HDMI_EOTF_SMPTE_ST2084 2
#endif

static uint32_t hdr_blob[X12_OUT_MAX];

static uint32_t conn_prop_id(uint32_t obj, const char *name) {
    drmModeObjectPropertiesPtr ps =
        drmModeObjectGetProperties(card_fd, obj, DRM_MODE_OBJECT_CONNECTOR);
    if (!ps) {
        return 0;
    }
    uint32_t id = 0;
    for (uint32_t i = 0; i < ps->count_props; i++) {
        drmModePropertyPtr pr = drmModeGetProperty(card_fd, ps->props[i]);
        if (!pr) {
            continue;
        }
        if (strcmp(pr->name, name) == 0) {
            id = pr->prop_id;
        }
        drmModeFreeProperty(pr);
        if (id) {
            break;
        }
    }
    drmModeFreeObjectProperties(ps);
    return id;
}

static uint64_t conn_prop_enum(uint32_t obj, const char *prop,
                               const char *value) {
    uint32_t id = conn_prop_id(obj, prop);
    if (!id) {
        return 0;
    }
    uint64_t ret = 0;
    drmModePropertyPtr pr = drmModeGetProperty(card_fd, id);
    if (!pr) {
        return 0;
    }
    for (int i = 0; i < pr->count_enums; i++) {
        if (strcmp(pr->enums[i].name, value) == 0) {
            ret = (uint64_t)pr->enums[i].value;
            break;
        }
    }
    drmModeFreeProperty(pr);
    return ret;
}

static void hdr_arm(void) {
    for (int i = 0; i < n_out_slots; i++) {
        struct output *o = &outs[i];
        if (!o->live || !o->conn_id || hdr_blob[i]) {
            continue;
        }
        uint32_t prop = conn_prop_id(o->conn_id, "HDR_OUTPUT_METADATA");
        if (!prop) {
            fprintf(stderr, "kms backend: head %s has no HDR_OUTPUT_METADATA\n",
                    o->name);
            continue;
        }
        struct hdr_output_metadata meta;
        memset(&meta, 0, sizeof meta);
        meta.metadata_type = HDMI_STATIC_METADATA_TYPE1;
        struct hdr_metadata_infoframe *fi = &meta.hdmi_metadata_type1;
        fi->eotf = HDMI_EOTF_SMPTE_ST2084;
        fi->metadata_type = HDMI_STATIC_METADATA_TYPE1;
        // BT.2020 primaries corrected from DCI-P3
        fi->display_primaries[0].x = 35400;
        fi->display_primaries[0].y = 14600;
        fi->display_primaries[1].x = 8500;
        fi->display_primaries[1].y = 39850;
        fi->display_primaries[2].x = 6550;
        fi->display_primaries[2].y = 2300;
        fi->white_point.x = 15635;
        fi->white_point.y = 16450;
        fi->max_display_mastering_luminance = 1000;
        fi->min_display_mastering_luminance = 1;
        fi->max_cll = 1000;
        fi->max_fall = 400;
        uint32_t blob = 0;
        if (drmModeCreatePropertyBlob(card_fd, &meta, sizeof meta, &blob) !=
            0) {
            fprintf(stderr, "kms backend: hdr blob refused on %s: %s\n",
                    o->name, strerror(errno));
            drmModeDestroyPropertyBlob(card_fd, blob);
            continue;
        }
        if (drmModeObjectSetProperty(card_fd, o->conn_id,
                                     DRM_MODE_OBJECT_CONNECTOR, prop,
                                     blob) != 0) {
            fprintf(stderr, "kms backend: hdr metadata refused on %s: %s\n",
                    o->name, strerror(errno));
            drmModeDestroyPropertyBlob(card_fd, blob);
            continue;
        }
        hdr_blob[i] = blob;
        fprintf(stderr, "kms backend: hdr armed on %s (pq, bt.2020)\n",
                o->name);
        uint64_t cs =
            conn_prop_enum(o->conn_id, "Colorspace", "BT2020_RGB");
        if (cs) {
            uint32_t cs_id = conn_prop_id(o->conn_id, "Colorspace");
            drmModeObjectSetProperty(card_fd, o->conn_id,
                                     DRM_MODE_OBJECT_CONNECTOR, cs_id, cs);
        }
    }
}

static void hdr_disarm(void) {
    for (int i = 0; i < X12_OUT_MAX; i++) {
        if (!hdr_blob[i]) {
            continue;
        }
        struct output *o = &outs[i];
        if (o->conn_id) {
            uint32_t prop = conn_prop_id(o->conn_id, "HDR_OUTPUT_METADATA");
            if (prop) {
                drmModeObjectSetProperty(card_fd, o->conn_id,
                                         DRM_MODE_OBJECT_CONNECTOR, prop, 0);
            }
        }
        drmModeDestroyPropertyBlob(card_fd, hdr_blob[i]);
        hdr_blob[i] = 0;
    }
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void push_event(int kind, uint32_t cookie, uint64_t ts, int out) {
    if (so_evq_n < (int)(sizeof so_evq / sizeof so_evq[0])) {
        so_evq[so_evq_n].kind = kind;
        so_evq[so_evq_n].cookie = cookie;
        so_evq[so_evq_n].ts = ts;
        so_evq[so_evq_n].out = out;
        so_evq_n++;
    }
}

// dumb buffer lifecycle through the raw drm ioctls
static void dumb_free(int fd, struct dumb_bo *b);

static int dumb_alloc(int fd, struct dumb_bo *b, uint32_t w, uint32_t h) {
    struct drm_mode_create_dumb arg = { .width = w, .height = h, .bpp = 32 };
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &arg) != 0) {
        return -1;
    }
    b->left = b->top = 0;
    b->right = w;
    b->bottom = h;
    b->handle = arg.handle;
    b->pitch = arg.pitch;
    b->size = arg.size;
    if (drmModeAddFB(fd, w, h, 24, 32, b->pitch, b->handle, &b->fb_id) !=
        0) {
        goto fail;
    }
    struct drm_mode_map_dumb map = { .handle = b->handle };
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0) {
        goto fail;
    }
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                  map.offset);
    if (b->map == MAP_FAILED) {
        b->map = NULL;
        goto fail;
    }
    return 0;
fail: {
        int error=errno;
        dumb_free(fd,b);
        errno=error;
        return -1;
    }
}

static void dumb_free(int fd, struct dumb_bo *b) {
    if (b->map) {
        munmap(b->map, b->size);
        b->map = NULL;
    }
    if (b->fb_id) {
        drmModeRmFB(fd, b->fb_id);
        b->fb_id = 0;
    }
    if (b->handle) {
        struct drm_mode_destroy_dumb arg = { .handle = b->handle };
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &arg);
        b->handle = 0;
    }
}

// The cursor ioctl expects ARGB8888 in a padded device-sized buffer.
// Alternate handles on shape changes. Ordinary movement only updates XY.
static struct {
    struct dumb_bo bo[2];
    uint32_t crtc, w, h;
    uint64_t serial;
    int front, disabled;
    int32_t x, y;
} pointer_plane;

static void cursor_hide(void) {
    if (pointer_plane.crtc)
        drmModeSetCursor(card_fd, pointer_plane.crtc, 0, 0, 0);
    pointer_plane.crtc = 0;
}

static void cursor_reset(void) {
    cursor_hide();
    for (int i = 0; i < 2; i++) dumb_free(card_fd, &pointer_plane.bo[i]);
    memset(&pointer_plane, 0, sizeof pointer_plane);
}

static int kms_cursor(int32_t x, int32_t y, uint32_t w, uint32_t h,
                      const uint8_t *pixels, uint32_t stride, uint64_t serial) {
    if (!pixels) { cursor_hide(); return 0; }
    if (seat_paused || ppm_path[0] || pointer_plane.disabled || !w || !h ||
        !serial || stride < (uint64_t)w * 4 || getenv("X12_SW_CURSOR")) return 0;
    struct output *head = NULL;
    for (int i = 0; i < n_out_slots; i++) {
        struct output *o = &outs[i];
        if (!output_active(o) || (int64_t)x+w <= o->x || (int64_t)y+h <= o->y ||
            x >= o->x + o->mode.hdisplay || y >= o->y + o->mode.vdisplay) continue;
        if (head) return 0; // crossing the seam needs two cursor planes
        head = o;
    }
    if (!head) return 0;
    x -= head->x;
    y -= head->y;
    if (!pointer_plane.w) {
        uint64_t cw = 64, ch = 64;
        if (drmGetCap(card_fd, DRM_CAP_CURSOR_WIDTH, &cw)) cw = 64;
        if (drmGetCap(card_fd, DRM_CAP_CURSOR_HEIGHT, &ch)) ch = 64;
        if (!cw || !ch || cw > 512 || ch > 512) goto failed;
        pointer_plane.w = cw;
        pointer_plane.h = ch;
    }
    if (w > pointer_plane.w || h > pointer_plane.h) return 0;
    if (pointer_plane.crtc != head->crtc_id) cursor_hide();
    int update = !pointer_plane.crtc || serial != pointer_plane.serial;
    if (update) {
        int back = 1 - pointer_plane.front;
        struct dumb_bo *b = &pointer_plane.bo[back];
        if (!b->map && dumb_alloc(card_fd, b, pointer_plane.w, pointer_plane.h))
            goto failed;
        if (b->pitch != pointer_plane.w*4) goto failed;
        memset(b->map, 0, b->size);
        for (uint32_t j = 0; j < h; j++)
            memcpy((uint8_t *)b->map + j*b->pitch, pixels + (size_t)j*stride, w*4);
        if (drmModeSetCursor(card_fd, head->crtc_id, b->handle,
                             pointer_plane.w, pointer_plane.h)) goto failed;
        static int logged;
        if (!logged) fprintf(stderr, "kms backend: hardware cursor enabled\n");
        logged = 1;
        pointer_plane.crtc = head->crtc_id;
        pointer_plane.front = back;
        pointer_plane.serial = serial;
    }
    if (update || x != pointer_plane.x || y != pointer_plane.y) {
        if (drmModeMoveCursor(card_fd, head->crtc_id, x, y)) goto failed;
        pointer_plane.x = x;
        pointer_plane.y = y;
    }
    return 1;
failed:
    cursor_reset();
    pointer_plane.disabled = 1;
    fprintf(stderr, "kms backend: software cursor fallback\n");
    return 0;
}

static void vrr_restore(struct output *o);
static void vrr_start(struct output *o);

// the compositor hook the readback fallback needs once the gbm path
// retires: the canvas the screen stopped mirroring must repaint whole
void x12_comp_full_damage(void);

// every round checks whether a gbm flip the kernel never confirmed
// wedged the present slots; past the grace window the gbm path retires
// for the session and the compositor walks down to the gl readback,
// which always ends in a dumb-buffer flip the screen takes
static void pres_watchdog(void) {
    if (pres_disabled || seat_paused || ppm_path[0] || !atomic_ok) {
        return;
    }
    int stuck = pres_pending >= 0;
    for (int h = 0; h < X12_GPU_HEADS && !stuck; h++) {
        stuck = pres_head_pending[h] >= 0;
    }
    if (!stuck) {
        pres_stuck_since_ns = 0;
        return;
    }
    int64_t now = (int64_t)now_ns();
    if (!pres_stuck_since_ns) {
        pres_stuck_since_ns = now;
        return;
    }
    if (now - pres_stuck_since_ns < 10000000000ll) {
        return;
    }
    pres_disabled = 1;
    pres_stuck_since_ns = 0;
    // the wedged slots are gone with the verdict, the readback present
    // owns the screen from here on
    pres_pending = -1;
    for (int h = 0; h < X12_GPU_HEADS; h++) {
        pres_head_pending[h] = -1;
    }
    fprintf(stderr, "kms: gbm flip never landed in 10 s, "
                    "the session falls back to the readback present\n");
    x12_comp_full_damage();
}

static void so_free(struct so_fb *b) {
    if (b->fb_id) {
        drmModeRmFB(card_fd, b->fb_id);
    }
    if (b->handle) {
        struct drm_gem_close gc = { .handle = b->handle };
        drmIoctl(card_fd, DRM_IOCTL_GEM_CLOSE, &gc);
    }
    b->fb_id = 0;
    b->handle = 0;
    b->in_use = 0;
    b->queued = 0;
}

static int mode_millihz(const drmModeModeInfo *m) {
    if (!m->htotal || !m->vtotal) {
        return 0;
    }
    return (int)((uint64_t)m->clock * 1000000ull /
                 ((uint64_t)m->htotal * m->vtotal));
}

// Keep the initial resolution, changing refresh only for requested profiles.
static drmModeModeInfo fastest_mode(const drmModeConnector *conn) {
    drmModeModeInfo best = conn->modes[0];
    for (int i = 1; i < conn->count_modes; ++i) {
        const drmModeModeInfo *m = &conn->modes[i];
        if (m->hdisplay != best.hdisplay || m->vdisplay != best.vdisplay ||
            (m->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN)) ||
            m->vscan > 1 || !m->clock || !m->htotal || !m->vtotal) continue;
        if (mode_millihz(m) > mode_millihz(&best)) best = *m;
    }
    return best;
}

static int activate_mode(struct output *o, drmModeModeInfo fallback) {
    int result = drmModeSetCrtc(card_fd, o->crtc_id, o->slot[0].fb_id, 0, 0,
                                &o->conn_id, 1, &o->mode);
    if (result && mode_millihz(&fallback) != mode_millihz(&o->mode)) {
        fprintf(stderr, "kms: %s %d mHz refused, retrying %d mHz\n", o->name,
                mode_millihz(&o->mode), mode_millihz(&fallback));
        o->mode = fallback;
        result = drmModeSetCrtc(card_fd, o->crtc_id, o->slot[0].fb_id, 0, 0,
                                &o->conn_id, 1, &o->mode);
    }
    return result;
}

// the kernel name pattern for a connector: type letter run plus the
// type id, the same spelling the drm sysfs tree uses
static const char *type_name(uint32_t type) {
    switch (type) {
    case DRM_MODE_CONNECTOR_VGA: return "VGA";
    case DRM_MODE_CONNECTOR_DVII: return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID: return "DVI-D";
    case DRM_MODE_CONNECTOR_DVIA: return "DVI-A";
    case DRM_MODE_CONNECTOR_Composite: return "Composite";
    case DRM_MODE_CONNECTOR_SVIDEO: return "SVIDEO";
    case DRM_MODE_CONNECTOR_LVDS: return "LVDS";
    case DRM_MODE_CONNECTOR_Component: return "Component";
    case DRM_MODE_CONNECTOR_9PinDIN: return "DIN";
    case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
    case DRM_MODE_CONNECTOR_HDMIA: return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB: return "HDMI-B";
    case DRM_MODE_CONNECTOR_TV: return "TV";
    case DRM_MODE_CONNECTOR_eDP: return "eDP";
    case DRM_MODE_CONNECTOR_DSI: return "DSI";
    case DRM_MODE_CONNECTOR_DPI: return "DPI";
    case DRM_MODE_CONNECTOR_WRITEBACK: return "Writeback";
    case DRM_MODE_CONNECTOR_SPI: return "SPI";
    case DRM_MODE_CONNECTOR_USB: return "USB";
    default: return "Virtual";
    }
}

static void fill_black(struct dumb_bo *b, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; y++) {
        memset((uint8_t *)b->map + (size_t)y * b->pitch, 0, (size_t)w * 4);
    }
}

// a connector takes a crtc no other head drives. the encoder behind it
// names the candidates, the bit mask keeps the picks apart
static uint32_t pick_crtc(drmModeRes *res, const drmModeConnector *conn) {
    if (conn->encoder_id) {
        drmModeEncoder *enc = drmModeGetEncoder(card_fd, conn->encoder_id);
        if (enc) {
            uint32_t id = enc->crtc_id;
            drmModeFreeEncoder(enc);
            for (int i = 0; i < n_used_crtcs; i++) {
                if (used_crtcs[i] == id) {
                    return 0;
                }
            }
            if (id) {
                return id;
            }
        }
    }
    for (int e = 0; e < conn->count_encoders; e++) {
        drmModeEncoder *ce = drmModeGetEncoder(card_fd, conn->encoders[e]);
        if (!ce) {
            continue;
        }
        uint32_t id = 0;
        for (int c = 0; c < res->count_crtcs; c++) {
            if (!(ce->possible_crtcs & (1u << c))) {
                continue;
            }
            int used = 0;
            for (int i = 0; i < n_used_crtcs; i++) {
                if (used_crtcs[i] == res->crtcs[c]) {
                    used = 1;
                    break;
                }
            }
            if (!used) {
                id = res->crtcs[c];
                break;
            }
        }
        drmModeFreeEncoder(ce);
        if (id) {
            return id;
        }
    }
    return 0;
}

// a head that goes down keeps its slot and its place on the canvas,
// only the chain and the scanout state die with the connector
static void out_take_down(struct output *o) {
    cursor_reset();
    vrr_restore(o);
    int oi = (int)(o - outs);
    uint64_t ts = now_ns();
    // scanout buffers riding this head never land now, their sessions
    // get the replacement credit instead of a lost buffer
    for (int i = 0; i < 2; i++) {
        if (so[i].in_use && so[i].out == oi) {
            push_event(X12_SCANOUT_REPLACED, so[i].cookie, ts, oi);
            so_free(&so[i]);
            if (so_front[oi] == &so[i]) {
                so_front[oi] = 0;
            }
        }
    }
    drmModeSetCrtc(card_fd, o->crtc_id, 0, 0, 0, NULL, 0, NULL);
    for (int k = 0; k < 2; k++) {
        dumb_free(card_fd, &o->slot[k]);
    }
    o->front = 0;
    o->pending = -1;
    for (int s = 0; s < 2*X12_GPU_HEADS; s++) pres_tested[s] = 0;
    if (oi >= 0 && oi < X12_GPU_HEADS) {
        pres_head_pending[oi] = pres_head_front[oi] = -1;
        pres_head_tag[oi].slot = -1;
    }
    o->live = 0;
    fprintf(stderr, "kms backend: output %d (%s) down\n", oi, o->name);
    push_out_event(X12_OUTPUT_REMOVED, oi);
}

// a returning connector gets a fresh pair of dumb buffers on its own
// mode, the tiling slot and the instance stay where they were
static int out_rearm(int oi) {
    struct output *o = &outs[oi];
    drmModeConnector *conn = drmModeGetConnector(card_fd, o->conn_id);
    if (!conn || conn->connection != DRM_MODE_CONNECTED ||
        conn->count_modes == 0) {
        if (conn) {
            drmModeFreeConnector(conn);
        }
        return 0;
    }
    drmModeModeInfo fallback = conn->modes[0];
    const char *hz = getenv("X12_REFRESH");
    o->mode = hz && !strcmp(hz, "max") ? fastest_mode(conn) : fallback;
    drmModeFreeConnector(conn);
    uint32_t w = o->mode.hdisplay, h = o->mode.vdisplay;
    for (int i = 0; i < 2; i++) {
        if (dumb_alloc(card_fd, &o->slot[i], w, h) != 0) {
            for (int k = 0; k < i; k++) {
                dumb_free(card_fd, &o->slot[k]);
            }
            return 0;
        }
        fill_black(&o->slot[i], w, h);
    }
    if (activate_mode(o, fallback) != 0) {
        fprintf(stderr, "kms backend: re-arm refused on %s: %s\n", o->name,
                strerror(errno));
        for (int k = 0; k < 2; k++) {
            dumb_free(card_fd, &o->slot[k]);
        }
        return 0;
    }
    o->front = 0;
    o->pending = -1;
    pres_tested[0] = pres_tested[1] = 0;
    o->live = 1;
    o->disabled = 0;
    vrr_start(o);
    fprintf(stderr, "kms backend: output %d (%s) back\n", oi, o->name);
    push_out_event(X12_OUTPUT_ADDED, oi);
    return 1;
}

// the seat pulls the master away around vt switches. pause drops the
// per fd state (gem handles die with the fd), the sessions riding a
// scanout get the replacement credit their frames never landed
static void kms_seat_pause(void *ud) {
    (void)ud;
    cursor_reset();
    for (int i = 0; i < n_out_slots; i++) vrr_restore(&outs[i]);
    seat_paused = 1;
    pres_pending = pres_front = -1;
    pres_evq_n = 0;
    pres_tag.mask = 0;
    for (int h = 0; h < X12_GPU_HEADS; h++) {
        pres_head_pending[h] = pres_head_front[h] = -1;
        pres_head_tag[h].slot = -1;
    }
    for (int i = 0; i < 2*X12_GPU_HEADS; ++i) {
        if (pres_fb[i]) {
            drmModeRmFB(card_fd, pres_fb[i]);
            pres_fb[i] = 0;
        }
    }
    for (int i = 0; i < n_out_slots; i++) {
        struct output *o = &outs[i];
        if (o->conn_id == 0) {
            continue;
        }
        for (int k = 0; k < 2; k++) {
            dumb_free(card_fd, &o->slot[k]);
        }
        o->front = 0;
        o->pending = -1;
    }
    for (int i = 0; i < 2; i++) {
        if (so[i].in_use) {
            push_event(X12_SCANOUT_REPLACED, so[i].cookie, now_ns(), so[i].out);
            so_free(&so[i]);
            for (int k = 0; k < X12_OUT_MAX; k++) {
                if (so_front[k] == &so[i]) {
                    so_front[k] = 0;
                }
            }
        }
    }
}

// resume rebuild: the chain is per fd state and the fd just changed,
// the mode and the slot stay where they were. a refused crtc means
// the head is gone for real and the hotplug path owns it from here
static void out_rebuild(int oi) {
    struct output *o = &outs[oi];
    uint32_t w = o->mode.hdisplay, h = o->mode.vdisplay;
    for (int i = 0; i < 2; i++) {
        if (dumb_alloc(card_fd, &o->slot[i], w, h) != 0) {
            for (int k = 0; k < i; k++) {
                dumb_free(card_fd, &o->slot[k]);
            }
            out_take_down(o);
            return;
        }
        fill_black(&o->slot[i], w, h);
    }
    if (drmModeSetCrtc(card_fd, o->crtc_id, o->slot[0].fb_id, 0, 0,
                       &o->conn_id, 1, &o->mode) != 0) {
        fprintf(stderr, "kms backend: resume refused on %s: %s\n", o->name,
                strerror(errno));
        for (int k = 0; k < 2; k++) {
            dumb_free(card_fd, &o->slot[k]);
        }
        out_take_down(o);
        return;
    }
    o->front = 0;
    o->pending = -1;
    vrr_start(o);
    fprintf(stderr, "kms backend: output %d (%s) back on its feet\n", oi,
            o->name);
}

static void kms_seat_resume(void *ud, int fd) {
    (void)ud;
    card_fd = fd;
    failed_generation = 0;
    // a fresh drm master deserves a fresh gbm attempt, the watchdog
    // verdict belonged to the old master
    pres_disabled = 0;
    pres_stuck_since_ns = 0;
    drmSetClientCap(card_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    atomic_ok = drmSetClientCap(card_fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0;
    probe_crtc_events();
    seat_paused = 0;
    for (int i = 0; i < n_out_slots; i++) {
        if (output_active(&outs[i])) {
            out_rebuild(i);
        }
    }
    flip_logged = flip_slow = 0;
    repaint_after_resume = 1;
    // cables may have moved while the vt was dark
    recheck_connectors();
}

// claims a free slot for one connected connector and arms its chain.
// returns the slot or -1 when nothing is free or usable
// property id of a named object property, 0 when the object has none
static int prop_get(uint32_t obj_type, uint32_t obj, const char *name,
                    uint64_t *out);

static uint32_t obj_prop(uint32_t obj_type, uint32_t obj, const char *name) {
    drmModeObjectPropertiesPtr p =
        drmModeObjectGetProperties(card_fd, obj, obj_type);
    if (!p) {
        return 0;
    }
    uint32_t id = 0;
    for (uint32_t i = 0; i < p->count_props && !id; i++) {
        drmModePropertyPtr pr = drmModeGetProperty(card_fd, p->props[i]);
        if (pr) {
            if (strcmp(pr->name, name) == 0) {
                id = pr->prop_id;
            }
            drmModeFreeProperty(pr);
        }
    }
    drmModeFreeObjectProperties(p);
    return id;
}

// the primary plane feeding a crtc: the type property names it, and a
// plane already bound to the crtc wins when the type stays hidden
static uint32_t pick_plane(const struct output *o) {
    drmModePlaneRes *pr = drmModeGetPlaneResources(card_fd);
    if (!pr) {
        return 0;
    }
    uint32_t id = 0, bound = 0, available = 0;
    for (uint32_t i = 0; i < pr->count_planes && !id; i++) {
        drmModePlane *pl = drmModeGetPlane(card_fd, pr->planes[i]);
        if (!pl) {
            continue;
        }
        if (pl->possible_crtcs & (1u << o->crtc_idx)) {
            uint64_t t = 0;
            if (prop_get(DRM_MODE_OBJECT_PLANE, pl->plane_id, "type", &t) == 0) {
                if (t == DRM_PLANE_TYPE_PRIMARY) {
                    if (pl->crtc_id == o->crtc_id) {
                        id = pl->plane_id;
                    } else if (!pl->crtc_id && !available) {
                        available = pl->plane_id;
                    }
                }
            } else if (pl->crtc_id == o->crtc_id) {
                bound = pl->plane_id;
            }
        }
        drmModeFreePlane(pl);
    }
    drmModeFreePlaneResources(pr);
    return id ? id : (bound ? bound : available);
}

// the six property ids the atomic commits address by, one lookup
static void cache_plane_props(uint32_t plane_id) {
    if (pl_props.fb_id) {
        return;
    }
    pl_props.fb_id = obj_prop(DRM_MODE_OBJECT_PLANE, plane_id, "FB_ID");
    pl_props.crtc_id = obj_prop(DRM_MODE_OBJECT_PLANE, plane_id, "CRTC_ID");
    pl_props.src_x = obj_prop(DRM_MODE_OBJECT_PLANE, plane_id, "SRC_X");
    pl_props.src_y = obj_prop(DRM_MODE_OBJECT_PLANE, plane_id, "SRC_Y");
    pl_props.src_w = obj_prop(DRM_MODE_OBJECT_PLANE, plane_id, "SRC_W");
    pl_props.src_h = obj_prop(DRM_MODE_OBJECT_PLANE, plane_id, "SRC_H");
}

static int kms_can_fence(void) {
    if (!atomic_ok || seat_paused) return 0;
    for (int i = 0; i < n_out_slots; i++)
        if (output_active(&outs[i]) && !outs[i].in_fence) return 0;
    return 1;
}

static int kms_modifier_supported(uint32_t format, uint64_t modifier) {
    uint64_t cap = 0;
    if (!atomic_ok || drmGetCap(card_fd, DRM_CAP_ADDFB2_MODIFIERS, &cap) || !cap)
        return 0;
    int heads = 0;
    for (int i = 0; i < n_out_slots; i++) {
        if (!output_active(&outs[i])) continue;
        uint64_t id = 0;
        if (prop_get(DRM_MODE_OBJECT_PLANE, outs[i].plane_id, "IN_FORMATS", &id) || !id)
            return 0;
        drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(card_fd, id);
        if (!blob) return 0;
        drmModeFormatModifierIterator it = {0};
        int found = 0;
        while (drmModeFormatModifierBlobIterNext(blob, &it)) {
            if (it.fmt == format && it.mod == modifier) { found = 1; break; }
        }
        drmModeFreePropertyBlob(blob);
        if (!found) {
            fprintf(stderr, "kms: %s plane %u lacks format %08x modifier %016llx\n",
                    outs[i].name, outs[i].plane_id, format, (unsigned long long)modifier);
            return 0;
        }
        heads++;
    }
    return heads > 0;
}

// turns one gpu frame slot into an fb on this device, the gem handle is
// dropped right after the wrap so only the fb keeps the buffer alive
static int pres_import(const struct x12_gpu_frame *frame, int head) {
    const struct x12_gpu_frame *f=frame->heads ? &frame->heads[head] : frame;
    int slot=frame->heads ? 2*head + f->slot : frame->slot;
    if (pres_fb[slot] && pres_generation[slot] == frame->generation) {
        return 1;
    }
    if (pres_fb[slot]) {
        drmModeRmFB(card_fd, pres_fb[slot]);
        pres_fb[slot] = 0;
    }
    uint32_t handle = 0;
    if (drmPrimeFDToHandle(card_fd, f->dmabuf_fd, &handle) != 0) {
        return 0;
    }
    uint32_t handles[4] = { handle, 0, 0, 0 };
    uint32_t pitches[4] = { f->stride, 0, 0, 0 };
    uint32_t offsets[4] = { 0, 0, 0, 0 };
    uint32_t fb = 0;
    int rc;
    if (f->modifier && f->modifier != DRM_FORMAT_MOD_INVALID) {
        uint64_t mods[4] = { f->modifier, 0, 0, 0 };
        rc = drmModeAddFB2WithModifiers(card_fd, f->width, f->height,
                                        f->format, handles, pitches,
                                        offsets, mods, &fb,
                                        DRM_MODE_FB_MODIFIERS);
    } else {
        rc = drmModeAddFB2(card_fd, f->width, f->height, f->format,
                           handles, pitches, offsets, &fb, 0);
    }
    struct drm_gem_close gc = { .handle = handle };
    drmIoctl(card_fd, DRM_IOCTL_GEM_CLOSE, &gc);
    if (rc != 0) {
        return 0;
    }
    pres_tested[slot] = 0;
    pres_fb[slot] = fb;
    pres_generation[slot] = frame->generation;
    return 1;
}

// drains flip events until the pending present landed or the device
// went quiet, a stuck flip must not wedge the next one
static void pres_wait(void) {
    for (int spin = 0; pres_pending >= 0 && spin < 64; spin++) {
        struct pollfd p = { .fd = card_fd, .events = POLLIN };
        if (poll(&p, 1, 100) <= 0) {
            break;
        }
        if (drmHandleEvent(card_fd, &evctx) != 0) {
            break;
        }
    }
    // A timeout does not release a buffer still owned by the display.
}

static char *kms_render_node(void) {
    return drmGetRenderDeviceNameFromFd(card_fd);
}

static int out_busy(const struct output *o);
static void out_wait(struct output *o);

static int kms_gpu_slot_ready(int slot, uint64_t generation) {
    if (pres_disabled || failed_generation == generation || seat_paused ||
        !atomic_ok || ppm_path[0]) {
        return 0;
    }
    pres_wait();
    if (pres_pending >= 0 || slot == pres_front) {
        return 0;
    }
    for (int i = 0; i < n_out_slots; ++i) {
        struct output *o = &outs[i];
        if (!output_active(o)) {
            continue;
        }
        if (!o->plane_id || !pl_props.fb_id) {
            return 0;
        }
        for (int j = 0; j < i; ++j) {
            if (output_active(&outs[j]) && (!crtc_events || outs[j].plane_id == o->plane_id)) {
                return 0;
            }
        }
        if (out_busy(o)) {
            out_wait(o);
            if (out_busy(o)) {
                return 0;
            }
        }
    }
    return 1;
}

// split present: one commit per head, every monitor flips at its own
// vblank. a head mid flip is skipped, its next frame rides the pass
// after its flip lands. each head owns a buffer pair, so the slots the
// compositor folds into are never the buffer a head still scans
static int present_heads(const struct x12_gpu_frame *frame) {
    if (failed_generation == frame->generation) {
        return 0;
    }
    int armed = 0;
    for (int h = 0; h < X12_GPU_HEADS; h++) {
        const struct x12_gpu_frame *t = &frame->heads[h];
        if (!t->width || t->slot < 0 || t->slot > 1) {
            continue;
        }
        if (pres_head_pending[h] >= 0) {
            continue;
        }
        if (h >= n_out_slots) {
            continue;
        }
        struct output *o = &outs[h];
        if (!output_active(o) || !o->plane_id || !o->crtc_id || !pl_props.fb_id ||
            t->dmabuf_fd < 0 ||
            t->origin_x != o->x || t->origin_y != o->y ||
            t->width != o->mode.hdisplay || t->height != o->mode.vdisplay) {
            continue;
        }
        if (!pres_import(frame, h)) {
            fprintf(stderr, "kms: GBM import failed on %s, using readback\n", o->name);
            failed_generation = frame->generation;
            return armed;
        }
        drmModeAtomicReqPtr rq = drmModeAtomicAlloc();
        if (!rq) {
            return armed;
        }
        if (frame->fence_fd >= 0 && (!o->in_fence ||
            drmModeAtomicAddProperty(rq, o->plane_id, o->in_fence, frame->fence_fd) < 0)) {
            drmModeAtomicFree(rq);
            return armed;
        }
        uint32_t ids[] = {pl_props.fb_id, pl_props.src_x, pl_props.src_y,
                          pl_props.src_w, pl_props.src_h, pl_props.crtc_id};
        uint32_t fb_id = pres_fb[2*h + t->slot];
        if (!pres_tested[2*h + t->slot])
            fprintf(stderr, "kms: %s fb=%u plane=%u source=%d,%d size=%ux%u\n",
                    o->name, fb_id, o->plane_id, 0, 0,
                    o->mode.hdisplay, o->mode.vdisplay);
        uint64_t values[] = {fb_id, 0, 0,
                             (uint64_t)o->mode.hdisplay << 16,
                             (uint64_t)o->mode.vdisplay << 16, o->crtc_id};
        int built = 1;
        for (size_t k = 0; k < sizeof ids / sizeof ids[0]; ++k) {
            if (!ids[k] || drmModeAtomicAddProperty(rq, o->plane_id,
                                                    ids[k], values[k]) < 0) {
                built = 0;
                break;
            }
        }
        if (!built) {
            drmModeAtomicFree(rq);
            return armed;
        }
        if (!pres_tested[2*h + t->slot]) {
            if (drmModeAtomicCommit(card_fd, rq, DRM_MODE_ATOMIC_TEST_ONLY, NULL)) {
                int error = errno;
                drmModeAtomicFree(rq);
                if (error != EBUSY && error != EINTR) {
                    failed_generation = frame->generation;
                    fprintf(stderr, "kms: GBM TEST_ONLY failed on %s (%s), using readback\n",
                            o->name, strerror(error));
                }
                return armed;
            }
            pres_tested[2*h + t->slot] = 1;
        }
        pres_head_tag[h].magic = FLIP_MAGIC_PRES;
        pres_head_tag[h].slot = t->slot;
        pres_head_tag[h].head = h;
        // Odd cookies distinguish GBM commits from aligned legacy
        // pointers, the value itself names the head and the slot.
        pres_head_tag[h].cookie = (pres_cookie += 2u) | 1u;
        int rc = drmModeAtomicCommit(card_fd, rq,
                                     DRM_MODE_PAGE_FLIP_EVENT |
                                         DRM_MODE_ATOMIC_NONBLOCK,
                                     (void *)pres_head_tag[h].cookie);
        int commit_error = errno;
        drmModeAtomicFree(rq);
        if (rc != 0) {
            errno = commit_error;
            if (errno != EBUSY && errno != EINTR) {
                fprintf(stderr, "kms backend: atomic commit rejected on %s (%s), using readback\n",
                        o->name, strerror(errno));
                failed_generation = frame->generation;
                return armed;
            }
            continue;
        }
        pres_head_pending[h] = t->slot;
        if (frame->presented_heads) *frame->presented_heads |= 1u << h;
        armed++;
    }
    if (armed) {
        static int logged_fence;
        if (!logged_fence && frame->fence_fd >= 0) {
            fprintf(stderr, "kms backend: native fence -> IN_FENCE_FD\n");
            logged_fence = 1;
        }
    }
    return armed;
}

// split present: the slot head may fold into right now, 0 while the
// head still scans or flips. called per head before the fold
static int kms_gpu_head_ready(int head, int *slot) {
    if (head < 0 || head >= X12_GPU_HEADS || head >= n_out_slots ||
        seat_paused || pres_disabled || !atomic_ok || ppm_path[0]) {
        return 0;
    }
    struct output *o = &outs[head];
    if (!output_active(o) || !o->plane_id || !pl_props.fb_id) {
        return 0;
    }
    // the main loop drains flip events every round, a landing that
    // arrived after the last pump clears on the next pass
    if (pres_head_pending[head] >= 0) {
        return 0;
    }
    if (slot) {
        *slot = pres_head_front[head] < 0 ? 0 : 1 - pres_head_front[head];
    }
    return 1;
}

// Move all live heads together. Otherwise an unchanged head could still
// scan out the BO being reused by the next frame.
static int kms_present_gpu(const struct x12_gpu_frame *frame,
                           const struct x12_rect *rects, int n_rects) {
    (void)rects;
    (void)n_rects;
    if (seat_paused || pres_disabled || !atomic_ok || !frame) {
        return 0;
    }
    if (frame->heads) {
        return present_heads(frame);
    }
    if (frame->slot < 0 || frame->slot > 1) {
        return 0;
    }
    if (pres_pending >= 0) {
        return 0;
    }
    uint32_t mask = 0;
    for (int i=0; i<n_out_slots; i++) {
        struct output *o=&outs[i];
        if (!output_active(o)) continue;
        if (!o->plane_id || !o->crtc_id || !pl_props.fb_id ||
            o->x < 0 || o->y < 0 || !o->mode.hdisplay || !o->mode.vdisplay ||
            (uint64_t)o->x + o->mode.hdisplay > frame->width ||
            (uint64_t)o->y + o->mode.vdisplay > frame->height) return 0;
        for (int j=0; j<i; j++)
            if (output_active(&outs[j]) && (outs[j].crtc_id == o->crtc_id ||
                outs[j].plane_id == o->plane_id)) return 0;
        mask |= 1u << i;
    }
    if (!crtc_events && (mask & (mask-1u))) return 0;
    if (!mask || frame->slot == pres_front) return 0;
    for (int h=0; h<n_out_slots; h++) {
        if (!(mask & (1u<<h))) continue;
        if (frame->heads) {
            const struct x12_gpu_frame *t=&frame->heads[h];
            if (t->origin_x!=outs[h].x || t->origin_y!=outs[h].y ||
                t->width!=outs[h].mode.hdisplay || t->height!=outs[h].mode.vdisplay ||
                t->dmabuf_fd<0 || t->slot!=frame->slot) return 0;
        }
        if (!pres_import(frame,h)) {
            fprintf(stderr,"kms: GBM import failed on %s, using readback\n",outs[h].name);
            failed_generation=frame->generation;
            return 0;
        }
        if (!frame->heads) break;
    }
    drmModeAtomicReqPtr rq = drmModeAtomicAlloc();
    if (!rq) {
        return 0;
    }
    int heads = 0;
    for (int oi = 0; oi < n_out_slots; oi++) {
        struct output *o = &outs[oi];
        if (!output_active(o) || !o->plane_id || !pl_props.fb_id) {
            continue;
        }
        if (frame->fence_fd >= 0 && (!o->in_fence ||
            drmModeAtomicAddProperty(rq, o->plane_id, o->in_fence, frame->fence_fd) < 0)) {
            drmModeAtomicFree(rq);
            return 0;
        }
        uint32_t ids[] = {pl_props.fb_id, pl_props.src_x, pl_props.src_y,
                          pl_props.src_w, pl_props.src_h, pl_props.crtc_id};
        uint32_t fb_id=pres_fb[frame->slot + (frame->heads ? 2*oi : 0)];
        if (!pres_tested[frame->slot])
            fprintf(stderr,"kms: %s fb=%u plane=%u source=%d,%d size=%ux%u\n",
                    o->name,fb_id,o->plane_id,frame->heads?0:o->x,frame->heads?0:o->y,
                    o->mode.hdisplay,o->mode.vdisplay);
        uint64_t values[] = {fb_id, frame->heads ? 0 : (uint64_t)o->x << 16,
                             frame->heads ? 0 : (uint64_t)o->y << 16, (uint64_t)o->mode.hdisplay << 16,
                             (uint64_t)o->mode.vdisplay << 16, o->crtc_id};
        for (size_t k = 0; k < sizeof ids / sizeof ids[0]; ++k) {
            if (!ids[k] || drmModeAtomicAddProperty(rq, o->plane_id,
                                                    ids[k], values[k]) < 0) {
                drmModeAtomicFree(rq);
                return 0;
            }
        }
        heads++;
    }
    if (!heads) {
        drmModeAtomicFree(rq);
        return 0;
    }
    // Check the actual FB and complete set of output planes before the
    // first flip of each imported BO. Re-import after resume resets this.
    if (!pres_tested[frame->slot]) {
        if (drmModeAtomicCommit(card_fd, rq, DRM_MODE_ATOMIC_TEST_ONLY, NULL)) {
            int error = errno;
            drmModeAtomicFree(rq);
            if (error != EBUSY && error != EINTR) {
                failed_generation = frame->generation;
                fprintf(stderr, "kms: GBM TEST_ONLY failed (%s), using readback\n",
                        strerror(error));
            }
            return 0;
        }
        pres_tested[frame->slot] = 1;
        fprintf(stderr, "kms: GBM slot %d passed TEST_ONLY on %d output(s)\n",
                frame->slot, heads);
    }
    pres_tag.magic = FLIP_MAGIC_PRES;
    pres_tag.slot = frame->slot;
    pres_tag.left = heads;
    pres_tag.mask = mask;
    for (int i=0; i<n_out_slots; i++) pres_tag.crtc[i]=outs[i].crtc_id;
    // Odd cookies distinguish GBM commits from aligned legacy pointers.
    // A delayed event from before a VT switch must not retire a new slot.
    pres_tag.cookie = (pres_tag.cookie + 2u) | 1u;
    int rc = drmModeAtomicCommit(card_fd, rq,
                                 DRM_MODE_PAGE_FLIP_EVENT |
                                     DRM_MODE_ATOMIC_NONBLOCK,
                                 (void *)pres_tag.cookie);
    int commit_error = errno;
    drmModeAtomicFree(rq);
    if (rc != 0) {
        errno = commit_error;
        if (errno != EBUSY && errno != EINTR) {
            fprintf(stderr, "kms backend: atomic commit rejected (%s), using readback\n",
                    strerror(errno));
            failed_generation = frame->generation;
        }
        return 0;
    }
    static int logged_fence;
    if (!logged_fence && frame->fence_fd >= 0) {
        fprintf(stderr, "kms backend: native fence -> IN_FENCE_FD\n");
        logged_fence = 1;
    }
    pres_pending = frame->slot;
    return 1;
}

static int kms_present_poll(struct x12_present_event *ev) {
    if (pres_evq_n == 0) {
        return 0;
    }
    *ev = pres_evq[0];
    for (int i = 1; i < pres_evq_n; i++) {
        pres_evq[i - 1] = pres_evq[i];
    }
    pres_evq_n--;
    return 1;
}

static int output_bring_up(drmModeRes *res, uint32_t conn_id) {
    drmModeConnector *conn = drmModeGetConnector(card_fd, conn_id);
    if (!conn) {
        return -1;
    }
    if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes == 0 ||
        conn->connector_type == DRM_MODE_CONNECTOR_WRITEBACK) {
        drmModeFreeConnector(conn);
        return -1;
    }
    uint32_t crtc_id = pick_crtc(res, conn);
    if (!crtc_id) {
        drmModeFreeConnector(conn);
        return -1;
    }
    int idx = -1;
    for (int i = 0; i < X12_OUT_MAX; i++) {
        if (!outs[i].live && outs[i].conn_id == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0 && n_out_slots < X12_OUT_MAX) {
        idx = n_out_slots;
    }
    if (idx < 0) {
        drmModeFreeConnector(conn);
        return -1;
    }
    struct output *o = &outs[idx];
    memset(o, 0, sizeof *o);
    o->magic = FLIP_MAGIC_OUT;
    o->conn_id = conn_id;
    o->crtc_id = crtc_id;
    for (int c = 0; c < res->count_crtcs; c++) {
        if (res->crtcs[c] == crtc_id) {
            o->crtc_idx = c;
        }
    }
    o->plane_id = pick_plane(o);
    if (o->plane_id) {
        cache_plane_props(o->plane_id);
    }
    drmModeModeInfo fallback = conn->modes[0];
    const char *hz = getenv("X12_REFRESH");
    o->mode = hz && !strcmp(hz, "max") ? fastest_mode(conn) : fallback;
    o->mm_w = conn->mmWidth;
    o->mm_h = conn->mmHeight;
    snprintf(o->name, sizeof o->name, "%s-%u", type_name(conn->connector_type),
             conn->connector_type_id);
    drmModeFreeConnector(conn);
    // outputs tile left to right at y zero, a fresh head takes the next
    // free place on the right edge of what is already there
    int32_t x = 0;
    for (int i = 0; i < n_out_slots; i++) {
        if (i != idx && output_active(&outs[i]) &&
            outs[i].x + (int32_t)outs[i].mode.hdisplay > x) {
            x = outs[i].x + (int32_t)outs[i].mode.hdisplay;
        }
    }
    o->x = x;
    o->y = 0;

    uint32_t w = o->mode.hdisplay, h = o->mode.vdisplay;
    for (int i = 0; i < 2; i++) {
        if (dumb_alloc(card_fd, &o->slot[i], w, h) != 0) {
            fprintf(stderr, "kms backend: dumb buffer refused on %s\n",
                    o->name);
            for (int k = 0; k < i; k++) {
                dumb_free(card_fd, &o->slot[k]);
            }
            o->conn_id = 0;
            o->magic = 0;
            return -1;
        }
        fill_black(&o->slot[i], w, h);
    }
    if (activate_mode(o, fallback) != 0) {
        fprintf(stderr, "kms backend: set crtc refused on %s: %s\n", o->name,
                strerror(errno));
        for (int k = 0; k < 2; k++) {
            dumb_free(card_fd, &o->slot[k]);
        }
        o->conn_id = 0;
        o->magic = 0;
        return -1;
    }
    o->front = 0;
    o->pending = -1;
    if (idx >= n_out_slots) {
        n_out_slots = idx + 1;
    }
    if (n_used_crtcs < (int)(sizeof used_crtcs / sizeof used_crtcs[0])) {
        used_crtcs[n_used_crtcs++] = crtc_id;
    }
    for (int s = 0; s < 2*X12_GPU_HEADS; s++) pres_tested[s] = 0;
    o->live = 1;
    fprintf(stderr, "kms backend: live %s %ux%u at %d mHz x=%d\n",
            o->name, w, h, (int)mode_millihz(&o->mode), x);
    vrr_start(o);
    return idx;
}

// the bounding box of every live head, the canvas the compositor draws
void x12_kms_bbox(uint32_t *w, uint32_t *h) {
    uint32_t cw = 0, ch = 0;
    for (int i = 0; i < n_out_slots; i++) {
        if (!output_active(&outs[i])) {
            continue;
        }
        if ((uint32_t)outs[i].x + outs[i].mode.hdisplay > cw) {
            cw = (uint32_t)outs[i].x + outs[i].mode.hdisplay;
        }
        if ((uint32_t)outs[i].y + outs[i].mode.vdisplay > ch) {
            ch = (uint32_t)outs[i].y + outs[i].mode.vdisplay;
        }
    }
    *w = cw;
    *h = ch;
}

static void handle_flip(unsigned int crtc, int fd, unsigned int seq, unsigned int tv_sec,
                         unsigned int tv_usec, void *user) {
    (void)fd;
    (void)seq;
    uint64_t ts = (uint64_t)tv_sec * 1000000000ull + (uint64_t)tv_usec * 1000ull;
    if (!user) {
        return;
    }
    struct so_fb *probe = user;
    if ((uintptr_t)user & 1u) {
        // split commits carry their own tag per head, the cookie value
        // names the head and the slot that just landed
        for (int h = 0; h < X12_GPU_HEADS; h++) {
            struct pres_head_tag *ht = &pres_head_tag[h];
            if ((uintptr_t)user != ht->cookie || ht->slot < 0 ||
                pres_head_pending[h] != ht->slot) {
                continue;
            }
            if (crtc && h < X12_OUT_MAX && outs[h].crtc_id &&
                outs[h].crtc_id != crtc) {
                continue;
            }
            int head = ht->head;
            int slot = ht->slot;
            pres_head_pending[h] = -1;
            pres_head_front[h] = slot;
            ht->slot = -1;
            if (head >= 0 && head < X12_OUT_MAX) {
                if (pres_evq_n < (int)(sizeof pres_evq / sizeof pres_evq[0]))
                    pres_evq[pres_evq_n++] = (struct x12_present_event){
                        .slot=slot, .out=head, .ts=ts};
                if (outs[head].live && so_front[head]) {
                    push_event(X12_SCANOUT_REPLACED, so_front[head]->cookie, ts, head);
                    so_free(so_front[head]);
                    so_front[head] = NULL;
                }
            }
            flip_landed("GBM, head");
            return;
        }
        struct pres_tag *pt = &pres_tag;
        if ((uintptr_t)user != pt->cookie || pres_pending < 0 || !pt->mask) return;
        // libdrm v2 callbacks lack a CRTC id. Only unambiguous single
        // output commits can be attributed without that information.
        int head = -1;
        if (!crtc && (pt->mask & (pt->mask - 1u))) return;
        for (int i=0; i<X12_OUT_MAX; i++) {
            if ((pt->mask & (1u<<i)) && (!crtc || pt->crtc[i] == crtc)) {
                head = i;
                break;
            }
        }
        if (head < 0) return;
        pt->mask &= ~(1u<<head);
        if (pres_evq_n < (int)(sizeof pres_evq / sizeof pres_evq[0]))
            pres_evq[pres_evq_n++] = (struct x12_present_event){
                .slot=pt->slot, .out=head, .ts=ts};
        // Acknowledge only the head whose replacement actually landed.
        if (outs[head].live && outs[head].crtc_id == pt->crtc[head] && so_front[head]) {
            push_event(X12_SCANOUT_REPLACED, so_front[head]->cookie, ts, head);
            so_free(so_front[head]);
            so_front[head] = NULL;
        }
        if (--pt->left > 0) return;
        flip_landed("GBM, all heads");
        pres_front = pt->slot;
        pres_pending = -1;
        return;
    }
    if (probe->magic == FLIP_MAGIC_SO) {
        struct so_fb *landed = user;
        int out = landed->out;
        // whatever this output showed before this landing is gone now,
        // a scanout buffer that leaves gets its replacement reported so
        // the release credit can go home
        if (so_front[out] && so_front[out] != landed) {
            push_event(X12_SCANOUT_REPLACED, so_front[out]->cookie, ts, out);
            so_free(so_front[out]);
            so_front[out] = 0;
        }
        // the client buffer hit the screen, the flip moment is the
        // scanout time the present feedback reports
        flip_landed("direct scanout");
        landed->queued = 0;
        push_event(X12_SCANOUT_LANDED, landed->cookie, ts, out);
        so_front[out] = landed;
        return;
    }
    // a dumb chain slot just landed on screen, the chain is free again
    // and whatever scanned out on that head is replaced
    struct output *o = user;
    int oi = (int)(o - outs);
    if (o->pending >= 0) {
        flip_landed(o->name);
        o->front = o->pending;
        o->pending = -1;
    }
    if (oi >= 0 && oi < X12_OUT_MAX && so_front[oi]) {
        push_event(X12_SCANOUT_REPLACED, so_front[oi]->cookie, ts, oi);
        so_free(so_front[oi]);
        so_front[oi] = 0;
    }
}

static void flip_handler(int fd, unsigned int seq, unsigned int sec,
                         unsigned int usec, void *user) {
    handle_flip(0, fd, seq, sec, usec, user);
}

static void flip_handler2(int fd, unsigned int seq, unsigned int sec,
                          unsigned int usec, unsigned int crtc, void *user) {
    if (user) fps_flip(crtc, (uint64_t)sec * 1000000000ull + (uint64_t)usec * 1000ull);
    handle_flip(crtc, fd, seq, sec, usec, user);
}

static void drain_flip_events(void) {
    struct pollfd p = { .fd = card_fd, .events = POLLIN };
    while (poll(&p, 1, 0) > 0 && (p.revents & POLLIN)) {
        if (drmHandleEvent(card_fd, &evctx) != 0) {
            return;
        }
    }
}

// one flip in flight per head, a second frame must wait its turn
static int out_busy(const struct output *o) {
    if (o->pending >= 0) {
        return 1;
    }
    int oi = (int)(o - outs);
    for (int i = 0; i < 2; i++) {
        if (so[i].in_use && so[i].queued && so[i].out == oi) {
            return 1;
        }
    }
    return 0;
}

// A late event must not allow the next composition to overwrite a live BO.
// Keep polling input, logind and the DRM fd while waiting.
static int kms_frame_wait_ms(void) {
    int busy = pres_pending >= 0;
    // split present: the composition only stalls when every head is mid
    // flip, a single slow monitor must not pace the others
    if (!busy && !seat_paused) {
        int active = 0, pending = 0, dumb_busy = 0;
        for (int i = 0; i < n_out_slots; i++) {
            if (!output_active(&outs[i])) continue;
            active++;
            if (i < X12_GPU_HEADS && pres_head_pending[i] >= 0) pending++;
            if (out_busy(&outs[i])) dumb_busy++;
        }
        busy = (active && pending == active) || (active && dumb_busy == active);
    }
    if (seat_paused || !busy) {
        waiting_since = 0;
        return 0;
    }
    uint64_t now = now_ns();
    if (!waiting_since) waiting_since = now;
    if (now - waiting_since > 1000000000ull && !flip_slow) {
        fprintf(stderr, "kms: no flip completion for 1s, pending GBM slot=%d\n", pres_pending);
        flip_slow = 1;
    }
    return 100;
}

// waits until the queued flip lands or the screen proves dead. the
// chain only holds two slots, a third frame must not race the flip
static void out_wait(struct output *o) {
    for (int spin = 0; out_busy(o) && spin < 64; spin++) {
        struct pollfd p = { .fd = card_fd, .events = POLLIN };
        if (poll(&p, 1, 100) <= 0) {
            break;
        }
        if (drmHandleEvent(card_fd, &evctx) != 0) {
            break;
        }
    }
    // A timeout cannot transfer ownership. Only flip_handler retires a slot.
}

static int kms_init(int argc, char **argv) {
    const char *node = NULL;
    // zero would read as "slot 0 in flight", the idle mark is -1
    for (int h = 0; h < X12_GPU_HEADS; h++) {
        pres_head_pending[h] = pres_head_front[h] = -1;
        pres_head_tag[h].slot = -1;
    }
    memset(&fps, 0, sizeof fps);
    fps.enabled = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--kms-node") == 0 && i + 1 < argc) {
            node = argv[++i];
        } else if (strcmp(argv[i], "--kms") == 0) {
            // the flag no longer eats what follows: a peek decides, the
            // next flag keeps its own argument
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                node = argv[i + 1];
            }
        }
        if (strcmp(argv[i], "--ppm") == 0 && i + 1 < argc) {
            snprintf(ppm_path, sizeof ppm_path, "%s", argv[i + 1]);
        } else if (strcmp(argv[i], "--heads") == 0 && i + 1 < argc) {
            max_heads = atoi(argv[++i]);
            if (max_heads < 1) {
                max_heads = 1;
            }
            if (max_heads > X12_OUT_MAX) {
                max_heads = X12_OUT_MAX;
            }
        } else if (strcmp(argv[i], "--hdr") == 0) {
            hdr_wanted = 1;
        } else if (strcmp(argv[i], "--no-fps-stats") == 0) {
            fps.enabled = 0;
        }
    }
    if (!node) {
        // Prefer a card with a connected monitor over a render-only GPU.
        glob_t cards = {0};
        static char picked[288];
        if (glob("/dev/dri/card[0-9]*", 0, NULL, &cards) == 0) {
            for (size_t i = 0; i < cards.gl_pathc; ++i) {
                const char *path = cards.gl_pathv[i];
                const char *name = strrchr(path, '/') + 1;
                if (name[4 + strspn(name + 4, "0123456789")]) {
                    continue;
                }
                if (!node) {
                    snprintf(picked, sizeof picked, "%s", path);
                    node = picked;
                }
                char pattern[320];
                snprintf(pattern, sizeof pattern, "/sys/class/drm/%s-*/status", name);
                glob_t outputs = {0};
                int live = 0;
                if (glob(pattern, 0, NULL, &outputs) == 0) {
                    for (size_t j = 0; j < outputs.gl_pathc && !live; ++j) {
                        FILE *f = fopen(outputs.gl_pathv[j], "r");
                        if (f) {
                            char state[32];
                            live = fscanf(f, "%31s", state) == 1 &&
                                   strcmp(state, "connected") == 0;
                            fclose(f);
                        }
                    }
                }
                globfree(&outputs);
                if (live) {
                    snprintf(picked, sizeof picked, "%s", path);
                    break;
                }
            }
        }
        globfree(&cards);
    }
    if (!node) {
        fprintf(stderr,
                "x12-server: --kms found no /dev/dri/cardN, pass "
                "--kms-node /dev/dri/card0 explicitly\n");
        return -1;
    }
    fprintf(stderr, "kms backend: requested card %s\n", node);
    fps.span_start = now_ns();
    static const struct x12_seat_ops seat_ops = {
        .on_pause = kms_seat_pause,
        .on_resume = kms_seat_resume,
    };
    if (x12_seat_open(&seat, node, &seat_ops, NULL) != 0) {
        return -1;
    }
    card_fd = x12_seat_fd(seat);
    // a dark vt hands the device out paused, give the switch a few
    // seconds to land before giving up on the screen
    for (int i = 0; i < 50 && card_fd < 0; i++) {
        x12_seat_pump(seat);
        usleep(100000);
        card_fd = x12_seat_fd(seat);
    }
    if (card_fd < 0) {
        fprintf(stderr,
                "x12-server: the drm device stays paused, switch to the "
                "session vt first\n");
        goto fail;
    }
    // universal planes for the primary plane hunt, atomic for the
    // direct gpu flips. both are optional, the legacy path stays
    drmSetClientCap(card_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    atomic_ok = drmSetClientCap(card_fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0;
    probe_crtc_events();
    if (atomic_ok) {
        fprintf(stderr, "kms backend: atomic flips armed\n");
    }

    // every connected connector claims a crtc and a chain, the heads
    // tile left to right in scan order
    drmModeRes *res = drmModeGetResources(card_fd);
    if (!res) {
        fprintf(stderr, "x12-server: drm probe failed on %s: %s\n", node,
                strerror(errno));
        goto fail;
    }
    for (int i = 0; i < res->count_connectors && n_out_slots < max_heads;
         i++) {
        output_bring_up(res, res->connectors[i]);
    }
    drmModeFreeResources(res);
    uint32_t live_w, live_h;
    x12_kms_bbox(&live_w, &live_h);
    if (!live_w || !live_h) {
        fprintf(stderr,
                "x12-server: no usable connector with a live crtc on %s\n",
                node);
        goto fail;
    }
    if (hdr_wanted) {
        hdr_arm();
    }

    memset(&evctx, 0, sizeof evctx);
    evctx.version = DRM_EVENT_CONTEXT_VERSION;
    evctx.page_flip_handler = flip_handler;
    evctx.page_flip_handler2 = flip_handler2;

    // hotplug arrives as a udev change on the drm subsystem, without
    // the monitor the pump falls back to polling every connector
    udev_ctx = udev_new();
    if (udev_ctx) {
        udev_mon = udev_monitor_new_from_netlink(udev_ctx, "udev");
        if (udev_mon) {
            udev_monitor_filter_add_match_subsystem_devtype(udev_mon, "drm",
                                                            NULL);
            if (udev_monitor_enable_receiving(udev_mon) == 0) {
                int mfd = udev_monitor_get_fd(udev_mon);
                int fl = fcntl(mfd, F_GETFL, 0);
                if (fl >= 0) {
                    fcntl(mfd, F_SETFL, fl | O_NONBLOCK);
                }
                printf("kms backend: hotplug monitor armed on udev\n");
            } else {
                udev_monitor_unref(udev_mon);
                udev_mon = NULL;
            }
        }
        if (!udev_mon) {
            udev_unref(udev_ctx);
            udev_ctx = NULL;
        }
    }
    return 0;

fail:
    for (int i = 0; i < X12_OUT_MAX; i++) {
        for (int k = 0; k < 2; k++) {
            dumb_free(card_fd, &outs[i].slot[k]);
        }
        outs[i].conn_id = 0;
    }
    n_out_slots = 0;
    n_used_crtcs = 0;
    x12_seat_close(seat);
    seat = NULL;
    card_fd = -1;
    return -1;
}

static void kms_destroy(void) {
    fps_report();
    if (udev_mon) {
        udev_monitor_unref(udev_mon);
        udev_mon = NULL;
    }
    if (udev_ctx) {
        udev_unref(udev_ctx);
        udev_ctx = NULL;
    }
    if (card_fd < 0) {
        return;
    }
    cursor_reset();
    for (int i = 0; i < n_out_slots; i++) vrr_restore(&outs[i]);
    if (hdr_wanted) {
        hdr_disarm();
    }
    for (int i = 0; i < X12_OUT_MAX; i++) {
        struct output *o = &outs[i];
        if (o->live) {
            out_wait(o);
        }
        for (int k = 0; k < 2; k++) {
            dumb_free(card_fd, &o->slot[k]);
        }
        if (o->live && o->crtc_id) {
            drmModeSetCrtc(card_fd, o->crtc_id, 0, 0, 0, NULL, 0, NULL);
        }
        o->live = 0;
        o->conn_id = 0;
    }
    for (int i = 0; i < 2; i++) {
        so_free(&so[i]);
    }
    for (int i = 0; i < X12_OUT_MAX; i++) {
        so_front[i] = 0;
    }
    for (int i = 0; i < 2*X12_GPU_HEADS; i++) {
        if (pres_fb[i]) {
            drmModeRmFB(card_fd, pres_fb[i]);
            pres_fb[i] = 0;
            pres_generation[i] = 0;
        }
    }
    pres_front = pres_pending = -1;
    for (int h = 0; h < X12_GPU_HEADS; h++) {
        pres_head_pending[h] = pres_head_front[h] = -1;
        pres_head_tag[h].slot = -1;
    }
    x12_seat_close(seat);
    seat = NULL;
    card_fd = -1;
}

static void kms_get_size(uint32_t *w, uint32_t *h) {
    x12_kms_bbox(w, h);
}

static void write_ppm(const char *path, const uint32_t *fb, uint32_t w,
                      uint32_t h) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "P6 %u %u 255\n", w, h);
    for (uint32_t i = 0; i < w * h; i++) {
        const uint8_t *p = (const uint8_t *)&fb[i];
        fputc(p[2], f);
        fputc(p[1], f);
        fputc(p[0], f);
    }
    fclose(f);
}

static int mark_output(struct output *o, const struct x12_rect *rects, int n) {
    int touched = 0;
    for (int i = 0; i < n; ++i) {
        int64_t x = (int64_t)rects[i].x - o->x, y = (int64_t)rects[i].y - o->y;
        int64_t end_x = x + rects[i].w, end_y = y + rects[i].h;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (end_x > o->mode.hdisplay) end_x = o->mode.hdisplay;
        if (end_y > o->mode.vdisplay) end_y = o->mode.vdisplay;
        if (x >= end_x || y >= end_y) continue;
        touched = 1;
        for (int j = 0; j < 2; j++) {
            struct dumb_bo *b = &o->slot[j];
            if (!b->right || x < b->left) b->left = (uint32_t)x;
            if (!b->bottom || y < b->top) b->top = (uint32_t)y;
            if (end_x > b->right) b->right = (uint32_t)end_x;
            if (end_y > b->bottom) b->bottom = (uint32_t)end_y;
        }
    }
    return touched;
}

static size_t copy_slot(struct output *o, int idx, const uint32_t *fb, uint32_t cw) {
    struct dumb_bo *b = &o->slot[idx];
    size_t bytes = (size_t)(b->right - b->left) * 4;
    size_t total = bytes * (b->bottom - b->top);
    for (uint32_t y = b->top; y < b->bottom; ++y) {
        const uint32_t *src = fb + ((size_t)o->y + y) * cw + o->x + b->left;
        memcpy((uint8_t *)b->map + (size_t)y * b->pitch + b->left * 4, src, bytes);
    }
    b->left = b->top = b->right = b->bottom = 0;
    return total;
}

static void kms_present(const uint32_t *fb, const struct x12_rect *rects,
                        int n_rects) {
    if (seat_paused) {
        // the master is away, the next present after the resume
        // rebuild carries the frame
        return;
    }
    pres_wait();
    if (pres_pending >= 0) {
        return;
    }
    uint32_t cw = 0, ch = 0;
    x12_kms_bbox(&cw, &ch);

    for (int oi = 0; oi < n_out_slots; oi++) {
        struct output *o = &outs[oi];
        if (!output_active(o)) {
            continue;
        }
        // only the outputs the damage touched flip, the rest keep
        // showing the frame they already have
        if (!mark_output(o, rects, n_rects)) continue;
        if (out_busy(o)) {
            // the previous flip has not landed, its slot must stay put
            out_wait(o);
            if (out_busy(o)) continue;
        }
        // the flip goes to the slot the screen is not reading
        int cur = 1 - o->front;
        struct dumb_bo *bo = &o->slot[cur];
        if (!bo->map) {
            continue;
        }
        copy_slot(o, cur, fb, cw);
        if (drmModePageFlip(card_fd, o->crtc_id, bo->fb_id,
                            DRM_MODE_PAGE_FLIP_EVENT, o) != 0) {
            fprintf(stderr, "x12-server: page flip failed on %s: %s\n",
                    o->name, strerror(errno));
            continue;
        }
        o->pending = cur;

    }
    if (ppm_path[0]) {
        write_ppm(ppm_path, fb, cw, ch);

    }
}

static int kms_output_count(void) {
    return n_out_slots;
}

static int kms_output_info(int out, struct x12_out_info *info) {
    if (out < 0 || out >= n_out_slots || !outs[out].live) {
        return 0;
    }
    struct output *o = &outs[out];
    info->x = o->x;
    info->y = o->y;
    info->width = o->disabled ? 0 : o->mode.hdisplay;
    info->height = o->disabled ? 0 : o->mode.vdisplay;
    info->mm_width = o->mm_w;
    info->mm_height = o->mm_h;
    info->refresh_millihz = o->disabled ? 0 : (uint32_t)mode_millihz(&o->mode);
    info->name = o->name;
    info->live = 1;
    return 1;
}

static struct x12_monitor_mode display_mode(const drmModeModeInfo *m) {
    if ((m->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN)) ||
        m->vscan > 1 || !m->hdisplay || !m->vdisplay)
        return (struct x12_monitor_mode){0};
    return (struct x12_monitor_mode){m->hdisplay, m->vdisplay, (uint32_t)mode_millihz(m)};
}

static int same_display_mode(struct x12_monitor_mode a, struct x12_monitor_mode b) {
    return a.width == b.width && a.height == b.height &&
           a.refresh_millihz == b.refresh_millihz;
}

static drmModeConnector *mode_connector(unsigned out) {
    if (seat_paused || out >= (unsigned)n_out_slots || !outs[out].live) return NULL;
    drmModeConnector *conn = drmModeGetConnectorCurrent(card_fd, outs[out].conn_id);
    if (conn && conn->connection != DRM_MODE_CONNECTED) {
        drmModeFreeConnector(conn);
        return NULL;
    }
    return conn;
}

static uint32_t kms_output_modes(unsigned out, struct x12_monitor_mode *modes, uint32_t capacity) {
    drmModeConnector *conn = mode_connector(out);
    if (!conn) return 0;
    uint32_t count = 0;
    for (int i = 0; i < conn->count_modes && count < capacity; i++) {
        struct x12_monitor_mode mode = display_mode(&conn->modes[i]);
        if (!mode.refresh_millihz || mode.width > X12_MONITOR_LIMIT ||
            mode.height > X12_MONITOR_LIMIT) continue;
        uint32_t j = 0;
        while (j < count && !same_display_mode(modes[j], mode)) j++;
        if (j == count) modes[count++] = mode;
    }
    drmModeFreeConnector(conn);
    return count;
}

static int apply_output_mode(struct output *o, drmModeModeInfo *mode, uint32_t fb_id) {
    if (!atomic_ok || !o->plane_id) {
        return drmModeSetCrtc(card_fd, o->crtc_id, fb_id, 0, 0,
                              mode ? &o->conn_id : NULL, mode ? 1 : 0, mode) == 0;
    }
    drmModeAtomicReqPtr req = drmModeAtomicAlloc();
    if (!req) return 0;
    uint32_t blob = 0;
    int ok = 0;
    if (mode && drmModeCreatePropertyBlob(card_fd, mode, sizeof *mode, &blob)) goto done;
    uint32_t w = mode ? mode->hdisplay : 0, h = mode ? mode->vdisplay : 0;
    const struct { uint32_t object, property; uint64_t value; } props[] = {
        {o->conn_id, obj_prop(DRM_MODE_OBJECT_CONNECTOR, o->conn_id, "CRTC_ID"),
         mode ? o->crtc_id : 0},
        {o->crtc_id, obj_prop(DRM_MODE_OBJECT_CRTC, o->crtc_id, "ACTIVE"), mode != NULL},
        {o->crtc_id, obj_prop(DRM_MODE_OBJECT_CRTC, o->crtc_id, "MODE_ID"), blob},
        {o->plane_id, pl_props.crtc_id, mode ? o->crtc_id : 0},
        {o->plane_id, pl_props.fb_id, fb_id},
        {o->plane_id, pl_props.src_x, 0},
        {o->plane_id, pl_props.src_y, 0},
        {o->plane_id, pl_props.src_w, (uint64_t)w << 16},
        {o->plane_id, pl_props.src_h, (uint64_t)h << 16},
        {o->plane_id, obj_prop(DRM_MODE_OBJECT_PLANE, o->plane_id, "CRTC_X"), 0},
        {o->plane_id, obj_prop(DRM_MODE_OBJECT_PLANE, o->plane_id, "CRTC_Y"), 0},
        {o->plane_id, obj_prop(DRM_MODE_OBJECT_PLANE, o->plane_id, "CRTC_W"), w},
        {o->plane_id, obj_prop(DRM_MODE_OBJECT_PLANE, o->plane_id, "CRTC_H"), h},
    };
    for (size_t i = 0; i < sizeof props / sizeof props[0]; i++)
        if (!props[i].property ||
            drmModeAtomicAddProperty(req, props[i].object, props[i].property, props[i].value) < 0)
            goto done;
    ok = !drmModeAtomicCommit(card_fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) &&
         !drmModeAtomicCommit(card_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
done:
    if (blob) drmModeDestroyPropertyBlob(card_fd, blob);
    drmModeAtomicFree(req);
    return ok;
}

static int kms_configure_output(const struct x12_monitor_request *req) {
    struct x12_monitor_mode want = req->mode;
    int enable = want.width && want.height && want.refresh_millihz;
    if (!enable && (want.width || want.height || want.refresh_millihz)) return 0;
    if (enable && (req->x < 0 || req->y < 0 ||
        (uint64_t)req->x + want.width > X12_MONITOR_LIMIT ||
        (uint64_t)req->y + want.height > X12_MONITOR_LIMIT)) return 0;

    drmModeConnector *conn = mode_connector(req->output);
    if (!conn) return 0;
    struct output *o = &outs[req->output];
    drmModeModeInfo next = {0};
    for (int i = 0; enable && i < conn->count_modes; i++) {
        if (same_display_mode(want, display_mode(&conn->modes[i]))) {
            next = conn->modes[i];
            break;
        }
    }
    drmModeFreeConnector(conn);
    if (enable && !next.hdisplay) return 0;
    if (!enable && o->disabled) return 1;

    uint64_t deadline = now_ns() + 300000000;
    while (kms_frame_wait_ms()) {
        struct pollfd p = {.fd = card_fd, .events = POLLIN};
        if (now_ns() >= deadline || poll(&p, 1, 25) < 0 ||
            ((p.revents & POLLIN) && drmHandleEvent(card_fd, &evctx))) return 0;
    }
    if (enable && !o->disabled && same_display_mode(want, display_mode(&o->mode))) {
        if (req->x == o->x && req->y == o->y) return 1;
    } else {
        struct dumb_bo buffers[2] = {0};
        for (int i = 0; enable && i < 2; i++) {
            if (dumb_alloc(card_fd, &buffers[i], want.width, want.height)) goto failed;
            fill_black(&buffers[i], want.width, want.height);
        }
        cursor_reset();
        repaint_after_resume = 1;
        if (!apply_output_mode(o, enable ? &next : NULL, buffers[0].fb_id)) goto failed;
        for (int i = 0; i < 2; i++) {
            dumb_free(card_fd, &o->slot[i]);
            o->slot[i] = buffers[i];
        }
        if (so_front[req->output]) {
            struct so_fb *old = so_front[req->output];
            push_event(X12_SCANOUT_REPLACED, old->cookie, now_ns(), req->output);
            so_free(old);
            so_front[req->output] = NULL;
        }
        o->front = 0;
        o->disabled = !enable;
        if (enable) {
            o->mode = next;
            vrr_start(o);
        }
        goto changed;
failed:
        for (int i = 0; i < 2; i++) dumb_free(card_fd, &buffers[i]);
        fprintf(stderr, "kms: mode change refused on %s\n", o->name);
        return 0;
    }
changed:
    if (enable) {
        o->x = req->x;
        o->y = req->y;
    }
    pres_tested[0] = pres_tested[1] = 0;
    push_out_event(X12_OUTPUT_CHANGED, req->output);
    fprintf(stderr, "kms: %s %ux%u at %u mHz origin=%d,%d\n",
            o->name, want.width, want.height, want.refresh_millihz, o->x, o->y);
    return 1;
}

// object properties by name, the type tag keeps the lookup on the
// right drm object class
static int prop_get(uint32_t obj_type, uint32_t obj, const char *name,
                    uint64_t *val) {
    drmModeObjectPropertiesPtr p =
        drmModeObjectGetProperties(card_fd, obj, obj_type);
    if (!p) {
        return -1;
    }
    int rc = -1;
    for (uint32_t i = 0; i < p->count_props; i++) {
        drmModePropertyPtr pr = drmModeGetProperty(card_fd, p->props[i]);
        if (pr && strcmp(pr->name, name) == 0) {
            *val = p->prop_values[i];
            rc = 0;
        }
        if (pr) {
            drmModeFreeProperty(pr);
        }
        if (rc == 0) {
            break;
        }
    }
    drmModeFreeObjectProperties(p);
    return rc;
}

static int set_vrr_property(struct output *o, int value) {
    uint32_t id = obj_prop(DRM_MODE_OBJECT_CRTC, o->crtc_id, "VRR_ENABLED");
    if (!id) return -1;
    if (!atomic_ok)
        return drmModeObjectSetProperty(card_fd, o->crtc_id, DRM_MODE_OBJECT_CRTC,
                                        id, value);
    drmModeAtomicReqPtr rq = drmModeAtomicAlloc();
    if (!rq) return -1;
    int rc = -1;
    if (drmModeAtomicAddProperty(rq, o->crtc_id, id, value) >= 0 &&
        !drmModeAtomicCommit(card_fd, rq, DRM_MODE_ATOMIC_TEST_ONLY, NULL))
        rc = drmModeAtomicCommit(card_fd, rq, 0, NULL);
    drmModeAtomicFree(rq);
    return rc;
}

static void vrr_restore(struct output *o) {
    if (o->vrr_saved) {
        (void)set_vrr_property(o, o->vrr_original);
        o->vrr_saved = 0;
    }
}

// the panel advertises its refresh window in the edid range limits
// descriptor, the mode list only bounds the fixed rates it happens to
// expose. returns 0 when the descriptor is absent
static int edid_vrr_range(uint32_t conn_id, int *min_millihz,
                          int *max_millihz) {
    uint64_t blob_id = 0;
    if (prop_get(DRM_MODE_OBJECT_CONNECTOR, conn_id, "EDID", &blob_id) != 0 ||
        !blob_id) {
        return 0;
    }
    drmModePropertyBlobPtr b = drmModeGetPropertyBlob(card_fd, blob_id);
    if (!b) {
        return 0;
    }
    int rc = 0;
    const uint8_t *e = b->data;
    // Range limits live in the base EDID, not at a fixed CTA offset.
    if (b->length >= 128 && e) {
        for (int i = 54; i <= 108; i += 18) {
            const uint8_t *d = e + i;
            if (!d[0] && !d[1] && !d[2] && d[3] == 0xfd && !d[4] &&
                d[5] > 0 && d[6] > d[5]) {
                *min_millihz = d[5] * 1000;
                *max_millihz = d[6] * 1000;
                rc = 1;
                break;
            }
        }
    }
    drmModeFreePropertyBlob(b);
    return rc;
}

static int kms_output_vrr(int out, uint32_t *min_millihz,
                          uint32_t *max_millihz) {
    if (out < 0 || out >= n_out_slots || !outs[out].live) {
        return 0;
    }
    uint64_t capable = 0;
    if (prop_get(DRM_MODE_OBJECT_CONNECTOR, outs[out].conn_id, "vrr_capable",
                 &capable) != 0 ||
        !capable) {
        return 0;
    }
    int mn = 0, mx = 0;
    if (edid_vrr_range(outs[out].conn_id, &mn, &mx) && mn > 0) {
        *min_millihz = (uint32_t)mn;
        *max_millihz = (uint32_t)mx;
        return 1;
    }
    // Fixed mode timings cannot establish an adaptive refresh interval.
    *min_millihz = *max_millihz = 0;
    return 1;
}

static int kms_set_vrr(int out, int enable) {
    if (out < 0 || out >= n_out_slots || !outs[out].live) {
        return -1;
    }
    uint64_t capable = 0;
    if (prop_get(DRM_MODE_OBJECT_CONNECTOR, outs[out].conn_id, "vrr_capable",
                 &capable) != 0 ||
        !capable) {
        return -1;
    }
    struct output *o = &outs[out];
    uint64_t previous = 0;
    if (seat_paused || prop_get(DRM_MODE_OBJECT_CRTC, o->crtc_id,
                                 "VRR_ENABLED", &previous)) return -1;
    if (!!previous == !!enable) return 0;
    if (set_vrr_property(o, !!enable)) return -1;
    if (!o->vrr_saved) {
        o->vrr_original = !!previous;
        o->vrr_saved = 1;
    }
    fprintf(stderr, "kms backend: %s VRR_ENABLED=%d\n", o->name, !!enable);
    return 0;
}

static void vrr_start(struct output *o) {
    o->in_fence = obj_prop(DRM_MODE_OBJECT_PLANE, o->plane_id, "IN_FENCE_FD");
    const char *want = getenv("X12_VRR");
    if (want && !strcmp(want, "1") && kms_set_vrr((int)(o - outs), 1))
        fprintf(stderr, "kms backend: %s VRR unavailable\n", o->name);
}

// any drm change rechecks the connectors: cables that left take their
// head down and the session keeps running on the rest, new cables take
// free slots and never steal the identity of a down head
static void recheck_connectors(void) {
    for (int i = 0; i < n_out_slots; i++) {
        struct output *o = &outs[i];
        if (!o->conn_id) {
            continue;
        }
        drmModeConnector *conn = drmModeGetConnector(card_fd, o->conn_id);
        int connected = conn && conn->connection == DRM_MODE_CONNECTED &&
                        conn->count_modes > 0;
        if (conn) {
            drmModeFreeConnector(conn);
        }
        if (o->live && !connected) {
            out_take_down(o);
        } else if (!o->live && connected) {
            out_rearm(i);
        }
    }
    // connectors nobody ever saw take the next free slot
    drmModeRes *res = drmModeGetResources(card_fd);
    if (!res) {
        return;
    }
    for (int i = 0; i < res->count_connectors && n_out_slots < max_heads;
         i++) {
        int owned = 0;
        for (int k = 0; k < n_out_slots; k++) {
            if (outs[k].conn_id == res->connectors[i]) {
                owned = 1;
                break;
            }
        }
        if (owned) {
            continue;
        }
        drmModeConnector *conn =
            drmModeGetConnector(card_fd, res->connectors[i]);
        int connected = conn && conn->connection == DRM_MODE_CONNECTED &&
                        conn->count_modes > 0 &&
                        conn->connector_type != DRM_MODE_CONNECTOR_WRITEBACK;
        if (conn) {
            drmModeFreeConnector(conn);
        }
        if (!connected) {
            continue;
        }
        int idx = output_bring_up(res, res->connectors[i]);
        if (idx >= 0) {
            fprintf(stderr, "kms backend: output %d (%s) appeared\n", idx,
                    outs[idx].name);
            push_out_event(X12_OUTPUT_ADDED, idx);
        }
    }
    drmModeFreeResources(res);
}

static void drain_udev(void) {
    if (!udev_mon) {
        // no monitor, the connectors are polled every so often instead
        static int counter;
        if (++counter % 50 == 0) {
            recheck_connectors();
        }
        return;
    }
    int changed = 0;
    struct udev_device *dev;
    while ((dev = udev_monitor_receive_device(udev_mon)) != NULL) {
        changed = 1;
        udev_device_unref(dev);
    }
    if (changed) {
        recheck_connectors();
    }
}

static int kms_output_poll(struct x12_output_event *ev) {
    if (out_evq_n == 0) {
        return 0;
    }
    *ev = out_evq[0];
    for (int i = 1; i < out_evq_n; i++) {
        out_evq[i - 1] = out_evq[i];
    }
    out_evq_n--;
    return 1;
}

static int kms_event_fd(void) {
    return seat_paused ? -1 : card_fd;
}

static void kms_pump(void) {
    // the seat drains its signals first: a pause may land here and
    // the rest of the turn must stay off the fd
    int was_paused = seat_paused;
    x12_seat_pump(seat);
    if (was_paused != seat_paused) x12_input_active(!seat_paused);
    if (seat_paused) {
        return;
    }
    // flip completions land here every loop turn and free the chains,
    // cable moves arrive on the udev monitor next to them
    drain_flip_events();
    drain_udev();
    // a flip the kernel never confirmed wedges the gbm slots, the
    // watchdog retires the path before the session paints into a
    // canvas nobody shows
    pres_watchdog();
}

static int kms_repaint(void) {
    int need = repaint_after_resume && !seat_paused;
    if (need) repaint_after_resume = 0;
    return need;
}

static int kms_halt_requested(void) {
    return 0;
}

// Test exactly the state we will submit. Legacy hosts keep page flips.
static int direct_flip(struct output *o, uint32_t fb_id, struct so_fb *tag) {
    if (!atomic_ok)
        return drmModePageFlip(card_fd, o->crtc_id, fb_id, DRM_MODE_PAGE_FLIP_EVENT, tag);
    if (!o->plane_id) return -1;
    drmModeAtomicReqPtr rq = drmModeAtomicAlloc();
    if (!rq) return -1;
    uint32_t ids[] = {pl_props.fb_id, pl_props.crtc_id, pl_props.src_x,
                      pl_props.src_y, pl_props.src_w, pl_props.src_h};
    uint64_t vals[] = {fb_id, o->crtc_id, 0, 0, (uint64_t)o->mode.hdisplay << 16,
                       (uint64_t)o->mode.vdisplay << 16};
    int rc = -1;
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        if (!ids[i] || drmModeAtomicAddProperty(rq, o->plane_id, ids[i], vals[i]) < 0)
            goto done;
    }
    if (!drmModeAtomicCommit(card_fd, rq, DRM_MODE_ATOMIC_TEST_ONLY, NULL))
        rc = drmModeAtomicCommit(card_fd, rq, DRM_MODE_ATOMIC_NONBLOCK |
                                  DRM_MODE_PAGE_FLIP_EVENT, tag);
done:
    drmModeAtomicFree(rq);
    return rc;
}

static int kms_scanout(const struct x12_scanout_req *req) {
    if (seat_paused) {
        // 0 means the caller composites this round, which is exactly
        // what a dark vt wants
        return 0;
    }
    if (ppm_path[0] || getenv("X12_NO_SCANOUT") || !req || req->dmabuf_fd < 0) {
        return 0;
    }
    if (req->out < 0 || req->out >= n_out_slots || !output_active(&outs[req->out])) {
        return 0;
    }
    pres_wait();
    if (pres_pending >= 0) {
        return 0;
    }
    struct output *o = &outs[req->out];
    if (out_busy(o)) {
        out_wait(o);
    }
    if (out_busy(o)) {
        // a flip never reported, the caller composites this round
        return 0;
    }
    struct so_fb *b = 0;
    for (int i = 0; i < 2; i++) {
        if (!so[i].in_use) {
            b = &so[i];
            break;
        }
    }
    if (!b) {
        return 0;
    }
    // the client buffer becomes a gem handle on this device and an fb
    // the crtc can flip to directly, no copy anywhere
    uint32_t handle = 0;
    if (drmPrimeFDToHandle(card_fd, req->dmabuf_fd, &handle) != 0) {
        return 0;
    }
    uint32_t handles[4] = { handle, 0, 0, 0 };
    uint32_t pitches[4] = { req->stride, 0, 0, 0 };
    uint32_t offsets[4] = { 0, 0, 0, 0 };
    uint32_t fb_id = 0;
    int rc;
    if (req->modifier && req->modifier != DRM_FORMAT_MOD_INVALID) {
        uint64_t mods[4] = { req->modifier, 0, 0, 0 };
        rc = drmModeAddFB2WithModifiers(card_fd, req->width, req->height,
                                        req->format, handles, pitches,
                                        offsets, mods, &fb_id,
                                        DRM_MODE_FB_MODIFIERS);
    } else {
        rc = drmModeAddFB2(card_fd, req->width, req->height, req->format,
                           handles, pitches, offsets, &fb_id, 0);
    }
    if (rc != 0) {
        struct drm_gem_close gc = { .handle = handle };
        drmIoctl(card_fd, DRM_IOCTL_GEM_CLOSE, &gc);
        return 0;
    }
    if (direct_flip(o, fb_id, b) != 0) {
        fprintf(stderr, "x12-server: scanout flip failed on %s: %s\n",
                o->name, strerror(errno));
        drmModeRmFB(card_fd, fb_id);
        struct drm_gem_close gc = { .handle = handle };
        drmIoctl(card_fd, DRM_IOCTL_GEM_CLOSE, &gc);
        return 0;
    }
    b->magic = FLIP_MAGIC_SO;
    b->in_use = 1;
    b->queued = 1;
    b->out = req->out;
    b->fb_id = fb_id;
    b->handle = handle;
    b->cookie = req->cookie;
    return 1;
}

static int kms_scanout_poll(struct x12_scanout_event *ev) {
    if (so_evq_n == 0) {
        return 0;
    }
    *ev = so_evq[0];
    for (int i = 1; i < so_evq_n; i++) {
        so_evq[i - 1] = so_evq[i];
    }
    so_evq_n--;
    return 1;
}

const struct x12_backend_ops x12_backend_kms = {
    .init = kms_init,
    .get_size = kms_get_size,
    .repaint_requested = kms_repaint,
    .present = kms_present,
    .render_node = kms_render_node,
    .frame_wait_ms = kms_frame_wait_ms,
    .gpu_slot_ready = kms_gpu_slot_ready,
    .gpu_head_ready = kms_gpu_head_ready,
    .modifier_supported = kms_modifier_supported,
    .can_fence = kms_can_fence,
    .cursor = kms_cursor,
    .present_gpu = kms_present_gpu,
    .output_count = kms_output_count,
    .output_info = kms_output_info,
    .output_modes = kms_output_modes,
    .configure_output = kms_configure_output,
    .output_vrr = kms_output_vrr,
    .set_vrr = kms_set_vrr,
    .output_poll = kms_output_poll,
    .event_fd = kms_event_fd,
    .pump = kms_pump,
    .halt_requested = kms_halt_requested,
    .shutdown = kms_destroy,
    .host_cursor = 0,
    .scanout = kms_scanout,
    .scanout_poll = kms_scanout_poll,
    .present_poll = kms_present_poll,
};
