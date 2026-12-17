// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT

// x12 bridge DDX: an X server whose frame store is an X12 surface.
// skeleton milestone: the server starts, serves its X socket and holds
// a live X12 session. the output wave commits this frame store to the
// X12 server as a buffer, the input wave feeds dix from X12 seat
// events. structure follows the shadow framebuffer DDX pattern

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <X11/X.h>
#include <X11/Xproto.h>
#include <X11/Xos.h>
#include "scrnintstr.h"
#include "servermd.h"
#include "fb.h"
#include "gcstruct.h"
#include "mi.h"
#include "micmap.h"
#include "mipointer.h"
#include "cursorstr.h"
#include "miline.h"
#include "globals.h"
#include "regionstr.h"
#include "shadow.h"
#include "os.h"
#include "windowstr.h"
#include "pixmapstr.h"
#include "randrstr.h"
#include "present.h"
#include "glx_extinit.h"

#include "x12-client.h"
#include "x12-dri3.h"
#include "x12-glamor.h"
#include "x12-isolate.h"
#include "glamor.h"

#define X12_DEFAULT_W 800
#define X12_DEFAULT_H 480

static int x12_width, x12_height;

// the frame store dix renders into, the output wave hands this to the
// X12 server as a committed buffer
static unsigned char *fb_bits;
static int fb_padded_width;

// dirty rows the shadow layer reported while the x12 release gate was
// closed; the block handler retries them once the server freed the
// last frame
static RegionRec pending_damage;
static int pending_ready;
static ScreenPtr bridge_screen;

// the pump watchdog: damage that never leaves (a release gate the
// server stopped feeding, a dmabuf pump that keeps refusing) pins the
// screen on its startup frame, which is black with a live cursor.
// past the grace window the dmabuf swapchain retires and the pool
// pump, whose every byte crosses the wire as shared memory, takes
// over. the screen comes back even when the whole zero copy chain
// turned out broken on this gpu
static int64_t pump_stall_since_ns;
static int pump_first_frame_logged;
static int64_t screen_ready_ns;

static int64_t x12_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static void x12_swapchain_walkback(const char *why) {
    ScreenPtr pScreen = bridge_screen;
    ErrorF("Xx12: %s - the dmabuf pump walks back to the cpu pump\n", why);
    x12_glamor_target_destroy();
    x12_bridge_dmabuf_reset();
    if (pScreen) {
        BoxRec box = {0, 0, pScreen->width, pScreen->height};
        RegionReset(&pending_damage, &box);
        uint32_t w = (uint32_t)pScreen->width, h = (uint32_t)pScreen->height;
        // the pool carve must match the dix geometry again, the resize
        // re-commits the buffer and the next beat pushes the rows
        if (!x12_bridge_resize(w, h)) {
            ErrorF("Xx12: the pool pump resize refused, damage retries\n");
        }
    }
}

static void x12_pump_watchdog(void) {
    if (!pending_ready || !bridge_screen ||
        !RegionNotEmpty(&pending_damage)) {
        pump_stall_since_ns = 0;
        return;
    }
    int64_t now = x12_mono_ns();
    if (!pump_stall_since_ns) {
        pump_stall_since_ns = now;
        return;
    }
    if (now - pump_stall_since_ns < 8000000000ll) {
        return;
    }
    pump_stall_since_ns = 0;
    if (x12_bridge_dmabuf_active()) {
        x12_swapchain_walkback("damage made no progress for 8 s");
    } else {
        ErrorF("Xx12: the frame pump made no progress for 8 s, "
               "damage retries stay queued\n");
    }
}

// an explicit env geometry owns the session size, the mode driven
// auto resize must not override the operator's choice
static int geometry_fixed;
static int kms_layout;
static Bool cursor_delegated;

static ScreenBlockHandlerProcPtr saved_block;

// defined below the randr hooks, called from x12RRScreenSetSize
static Bool x12ResizeDix(ScreenPtr pScreen, int w, int h);
static GetImageProcPtr x12_saved_get_image;

// dix pixel reads of the root land on the glamor texture whose
// readback the drivers refuse through the mi path, the gl readback
// below keeps xwd and the screenshooter honest
static int
x12GetImageRoot(DrawablePtr pDraw, int x, int y, int w, int h,
                unsigned int format, unsigned long planeMask, char *dptrs)
{
    if (format != ZPixmap || (pDraw->type != DRAWABLE_WINDOW &&
                              pDraw->type != DRAWABLE_PIXMAP)) {
        return 0;
    }
    ScreenPtr pScreen = pDraw->pScreen;
    PixmapPtr pix;
    if (pDraw->type == DRAWABLE_PIXMAP) {
        pix = (PixmapPtr) pDraw;
        if (pix != pScreen->GetScreenPixmap(pScreen)) {
            return 0;
        }
    } else {
        WindowPtr win = (WindowPtr) pDraw;
        if (win != pScreen->root) {
            return 0;
        }
        pix = pScreen->GetScreenPixmap(pScreen);
    }
    if (!x12_glamor_active || !pix || pDraw->depth != 24 ||
        pDraw->bitsPerPixel != 32 || x < 0 || y < 0 || w <= 0 || h <= 0 ||
        w > pScreen->width-x || h > pScreen->height-y ||
        PixmapBytePad(w,24) != w*4) return 0;

    // XSHM supplies its own destination. Full RGB capture needs no staging copy.
    unsigned char *dst = (unsigned char *)dptrs;
    if (!x12_glamor_read_texture(pix,x,y,w,h,dst)) return 0;
    if ((planeMask & 0xfffffful) != 0xfffffful) {
        for (size_t i=0; i<(size_t)w*h; i++) {
            dst[4*i] &= planeMask;
            dst[4*i+1] &= planeMask >> 8;
            dst[4*i+2] &= planeMask >> 16;
        }
    }
    return 1;
}

static void
x12GetImage(DrawablePtr pDraw, int x, int y, int w, int h,
            unsigned int format, unsigned long planeMask, char *dptrs)
{
    if (x12GetImageRoot(pDraw, x, y, w, h, format, planeMask, dptrs)) {
        return;
    }
    x12_saved_get_image(pDraw, x, y, w, h, format, planeMask, dptrs);
}

// the single output of the rootful bridge, named after the backend
// output it mirrors; the mode tracks the session geometry
#define X12_RR_MAX_OUTS 8
static RRCrtcPtr x12_rr_crtc[X12_RR_MAX_OUTS];
static RROutputPtr x12_rr_output[X12_RR_MAX_OUTS];
static int x12_rr_nouts;
static uint32_t x12_rr_outs_gen;

// heads came or went: the crtc layout survives, only the connection
// state flips, a returning head reuses the same RR output
static void
x12RRUpdateConnections(void)
{
    for (int o = 0; o < x12_rr_nouts; o++) {
        const struct x12_bridge_out *out = x12_bridge_out_at((uint32_t)o);
        if (!out) {
            continue;
        }
        RROutputSetConnection(x12_rr_output[o],
                              out->live && out->have_mode ? RR_Connected
                                                          : RR_Disconnected);
    }
}
// geometry of the exported screen dmabuf, the resize re-export checks
// the new backing against it
static uint32_t dmabuf_w, dmabuf_h;

static RRModePtr
x12RRMode(struct x12_monitor_mode m)
{
    if (!m.width || !m.height) return NULL;
    char name[32];
    // RandR distinguishes rates by timing. Keep --mode WxH --rate Hz stable.
    snprintf(name, sizeof name, "%ux%u", m.width, m.height);
    uint64_t clock = ((uint64_t)m.width * m.height * m.refresh_millihz + 500) / 1000;
    xRRModeInfo info = {
        .width = m.width, .height = m.height, .hTotal = m.width, .vTotal = m.height,
        .dotClock = clock <= UINT32_MAX ? (CARD32)clock : 0, .nameLength = strlen(name)
    };
    return RRModeGet(&info, name);
}

static struct x12_monitor_mode
x12ModeFromRandR(RRModePtr mode)
{
    if (!mode) return (struct x12_monitor_mode){0};
    const xRRModeInfo *m = &mode->mode;
    uint64_t pixels = (uint64_t)m->hTotal * m->vTotal;
    uint32_t rate = pixels ? ((uint64_t)m->dotClock * 1000 + pixels / 2) / pixels : 0;
    return (struct x12_monitor_mode){m->width, m->height, rate};
}

static void
x12RRRefreshMode(ScreenPtr pScreen, int w, int h)
{
    (void)pScreen;
    int dpix = monitorResolution ? monitorResolution : 100;
    uint32_t max_w, max_h;
    x12_bridge_max_size(&max_w, &max_h);
    for (int o = 0; o < x12_rr_nouts; o++) {
        const struct x12_bridge_out *out = x12_bridge_out_at(o);
        if (!out || !x12_rr_crtc[o] || !x12_rr_output[o]) {
            continue;
        }
        if (!out->live) {
            RRCrtcNotify(x12_rr_crtc[o], NULL, out->org_x, out->org_y,
                         RR_Rotate_0, NULL, 0, NULL);
            continue;
        }
        if (!out->have_mode) continue;
        struct x12_monitor_mode current = {out->mode_w, out->mode_h, out->refresh_millihz};
        RRModePtr active = x12RRMode(current);
        RRModePtr modes[X12_MONITOR_MODES + 1];
        int n = 0;
        if (active) modes[n++] = active;
        // the connector mode list rides the display control channel
        // whenever the server has one, listing is not a kms-layout
        // privilege: xrandr needs the modes on the initial screen and
        // on every mode wave or it cannot switch anything
        if (x12_bridge_output_control()) {
            struct x12_monitor_mode available[X12_MONITOR_MODES];
            uint32_t count = x12_bridge_list_modes(o, available);
            if (!count) {
                // Preserve the last connector list through transient DRM failures.
                RROutputPtr rr = x12_rr_output[o];
                for (int i = 0; i < rr->numModes && n < X12_MONITOR_MODES + 1; i++) {
                    RRModePtr old = rr->modes[i];
                    if (old == active) continue;
                    RRModePtr retained = RRModeGet(&old->mode, old->name);
                    if (retained) modes[n++] = retained;
                }
            }
            for (uint32_t i = 0; i < count; i++) {
                struct x12_monitor_mode m = available[i];
                if (m.width > max_w || m.height > max_h ||
                    (m.width == current.width && m.height == current.height &&
                     m.refresh_millihz == current.refresh_millihz)) continue;
                RRModePtr mode = x12RRMode(m);
                if (mode) modes[n++] = mode;
            }
        }
        if (!RROutputSetModes(x12_rr_output[o], modes, n, n ? 1 : 0)) {
            for (int i = 0; i < n; i++) RRModeDestroy(modes[i]);
            continue;
        }
        RRCrtcNotify(x12_rr_crtc[o], active, out->org_x, out->org_y,
                     RR_Rotate_0, NULL, active ? 1 : 0, active ? &x12_rr_output[o] : NULL);
        if (kms_layout)
            ErrorF("Xx12: RandR %s %ux%u at %u mHz origin=%d,%d root=%dx%d\n",
                   out->name, out->mode_w, out->mode_h, out->refresh_millihz,
                   out->org_x, out->org_y, w, h);
        if (active && !x12_rr_output[o]->mmWidth)
            RROutputSetPhysicalSize(x12_rr_output[o], (out->mode_w * 25.4) / dpix,
                                    (out->mode_h * 25.4) / dpix);
    }
}

static Bool
x12RRCrtcSet(ScreenPtr pScreen, RRCrtcPtr crtc, RRModePtr mode, int x,
             int y, Rotation rotation, int numOutputs,
             RROutputPtr *outputs)
{
    (void)pScreen;
    if (kms_layout) {
        for (int i=0; i<x12_rr_nouts; i++) {
            if (crtc != x12_rr_crtc[i]) continue;
            const struct x12_bridge_out *o = x12_bridge_out_at(i);
            if (!o || !o->live) return !mode && !numOutputs;
            if (rotation != RR_Rotate_0 ||
                (mode && (numOutputs != 1 || !outputs || outputs[0] != x12_rr_output[i])) ||
                (!mode && numOutputs)) return FALSE;
            struct x12_monitor_mode requested = x12ModeFromRandR(mode);
            if (requested.width == o->mode_w && requested.height == o->mode_h &&
                requested.refresh_millihz == o->refresh_millihz &&
                x == o->org_x && y == o->org_y)
                return RRCrtcNotify(crtc, mode, x, y, rotation, NULL, numOutputs, outputs);
            if (!x12_isolate_display_control()) {
                // a refused mode change must say so: a silent FALSE reads
                // as a driver bug in xrandr's output
                ErrorF("Xx12: crtc %p denied display control for a mode change\n",
                       (void *)crtc);
                return FALSE;
            }
            if (!x12_bridge_configure_output(i, x, y, requested)) {
                ErrorF("Xx12: monitor refused %ux%u@%u mHz on %s\n",
                       requested.width, requested.height,
                       requested.refresh_millihz, o->name);
                return FALSE;
            }
            return RRCrtcNotify(crtc, mode, x, y, rotation, NULL, numOutputs, outputs);
        }
        return FALSE;
    }
    // the bridge owns the geometry, client mode requests land in the
    // notification and nothing else; the session follows the output
    return RRCrtcNotify(crtc, mode, x, y, rotation, NULL, numOutputs,
                        outputs);
}

static Bool
x12RROutputValidateMode(ScreenPtr pScreen, RROutputPtr output,
                        RRModePtr mode)
{
    rrScrPriv(pScreen);
    (void)output;
    return pScrPriv->minWidth <= mode->mode.width &&
           pScrPriv->maxWidth >= mode->mode.width &&
           pScrPriv->minHeight <= mode->mode.height &&
           pScrPriv->maxHeight >= mode->mode.height;
}

// the xwayland rootful shape: one crtc, one output, one mode, every
// resize replaces the mode; enough for xrandr reads and for i3
// the present extension rides the session flip feedback: the queue
// vblank hook parks the request and the x12_output present event fires
// it with the scanout timestamp, so completes carry real vblank times.
// the server is damage driven and stops flipping on an idle screen,
// and a present on an idle screen waits for the flip its own copy
// would cause, so every parked request arms a one shot timer at the
// refresh interval; msc counts display cycles, a refresh without a new
// frame is a real cycle too
#define X12_PRESENT_QUEUE 64
struct x12_present_wait {
    uint64_t event_id, target;
    int head;
    OsTimerPtr timer;
};
static present_screen_info_rec x12_present_info;
static struct x12_present_wait waits[X12_PRESENT_QUEUE];
struct head_clock { uint64_t ust, msc; };
static struct head_clock clocks[X12_RR_MAX_OUTS];

static int
present_head(RRCrtcPtr crtc)
{
    for (int i=0; i<x12_rr_nouts; i++)
        if (x12_rr_crtc[i] == crtc) return i;
    return 0;
}

static uint64_t
period_us(int head)
{
    const struct x12_bridge_out *o = x12_bridge_out_at(head);
    uint64_t rate = o && o->live && o->have_mode && o->refresh_millihz
        ? o->refresh_millihz : 60000;
    uint64_t us = (1000000000ULL + rate/2) / rate;
    return us < 1000 ? 1000 : us > 1000000 ? 1000000 : us;
}

// Count elapsed idle cycles without accumulating millisecond timer rounding.
static void
advance_clock(int head, uint64_t now)
{
    struct head_clock *c = &clocks[head];
    if (!c->ust) c->ust = now;
    if (now <= c->ust) return;
    uint64_t period = period_us(head);
    uint64_t ticks = (now - c->ust) / period;
    c->ust += ticks * period;
    c->msc += ticks;
}

static RRCrtcPtr
x12PresentGetCrtc(WindowPtr window)
{
    uint32_t nouts = x12_bridge_out_count();
    int32_t cx = window->drawable.x + window->drawable.width / 2;
    int32_t cy = window->drawable.y + window->drawable.height / 2;
    for (uint32_t o = 0; o < nouts && (int)o < x12_rr_nouts; o++) {
        const struct x12_bridge_out *out = x12_bridge_out_at(o);
        if (!out || !out->have_mode) {
            continue;
        }
        if (cx >= out->org_x && cx < out->org_x + (int32_t)out->mode_w &&
            cy >= out->org_y && cy < out->org_y + (int32_t)out->mode_h) {
            return x12_rr_crtc[o];
        }
    }
    return x12_rr_nouts > 0 ? x12_rr_crtc[0] : NULL;
}

static int
x12PresentGetUstMsc(RRCrtcPtr crtc, uint64_t *ust, uint64_t *msc)
{
    int h = present_head(crtc);
    advance_clock(h,GetTimeInMicros());
    *ust = clocks[h].ust;
    *msc = clocks[h].msc;
    return Success;
}

static void
complete_head(int h)
{
    // Detach the entire batch before notifying. A callback may queue again.
    uint64_t ready[X12_PRESENT_QUEUE];
    int n = 0;
    struct head_clock c = clocks[h];
    for (int i=0; i<X12_PRESENT_QUEUE; i++) {
        struct x12_present_wait *w = &waits[i];
        if (!w->timer || w->head != h || w->target > c.msc) continue;
        TimerFree(w->timer);
        w->timer = NULL;
        ready[n++] = w->event_id;
    }
    for (int i=0; i<n; i++) present_event_notify(ready[i],c.ust,c.msc);
}

static CARD32
next_timeout(int h, uint64_t now)
{
    uint64_t next = clocks[h].ust + period_us(h);
    return next > now ? (CARD32)((next-now+999)/1000) : 1;
}

static CARD32
x12PresentTimer(OsTimerPtr timer, CARD32 now, void *arg)
{
    (void)now;
    struct x12_present_wait *w = arg;
    int h = w->head;
    uint64_t t = GetTimeInMicros();
    advance_clock(h,t);
    if (w->target > clocks[h].msc) return next_timeout(h,t);
    // Xorg has unlinked this timer. Free it before any neighbour.
    TimerFree(timer);
    w->timer = NULL;
    uint64_t id = w->event_id;
    struct head_clock c = clocks[h];
    complete_head(h);
    present_event_notify(id,c.ust,c.msc);
    return 0;
}

static Bool
x12PresentQueueVblank(RRCrtcPtr crtc, uint64_t event_id, uint64_t msc)
{
    int h = present_head(crtc);
    uint64_t now = GetTimeInMicros();
    advance_clock(h,now);
    for (int i=0; i<X12_PRESENT_QUEUE; i++) {
        struct x12_present_wait *w = &waits[i];
        if (w->timer) continue;
        w->event_id = event_id;
        w->head = h;
        w->target = msc;
        w->timer = TimerSet(NULL,0,next_timeout(h,now),x12PresentTimer,w);
        return w->timer ? Success : BadAlloc;
    }
    return BadAlloc;
}

static void
x12PresentAbortVblank(RRCrtcPtr crtc, uint64_t event_id, uint64_t msc)
{
    (void)msc;
    for (int i=0; i<X12_PRESENT_QUEUE; i++) {
        struct x12_present_wait *w = &waits[i];
        if (w->timer && w->head == present_head(crtc) && w->event_id == event_id) {
            TimerFree(w->timer);
            w->timer = NULL;
            return;
        }
    }
}

// Copy feedback is not a vblank. Several surface tokens can share a flip.
void
x12_present_flip_seen(int head, uint64_t ts_ns, int is_flip)
{
    if (!is_flip || head < 0 || head >= x12_rr_nouts) return;
    uint64_t t = ts_ns/1000;
    struct head_clock *c = &clocks[head];
    if (t <= c->ust || t > GetTimeInMicros()+period_us(head)) return;
    uint64_t p = period_us(head);
    uint64_t ticks = c->ust ? (t-c->ust+p/2)/p : 1;
    c->msc += ticks;
    c->ust = t;
    complete_head(head);
}

static void
x12PresentInit(ScreenPtr pScreen)
{
    x12_present_info.version = PRESENT_SCREEN_INFO_VERSION;
    // Present copies can run immediately. Scanout remains gated by X12.
    x12_present_info.capabilities = PresentCapabilityAsync;
    x12_present_info.get_crtc = x12PresentGetCrtc;
    x12_present_info.get_ust_msc = x12PresentGetUstMsc;
    x12_present_info.queue_vblank = x12PresentQueueVblank;
    x12_present_info.abort_vblank = x12PresentAbortVblank;
    present_screen_init(pScreen, &x12_present_info);
}

static Bool
x12RandRInit(ScreenPtr pScreen)
{
    rrScrPriv(pScreen);
    uint32_t pool_w, pool_h;
    x12_bridge_max_size(&pool_w, &pool_h);
    pScrPriv->rrCrtcSet = x12RRCrtcSet;
    pScrPriv->rrOutputValidateMode = x12RROutputValidateMode;
    // the client visible range is what the session can legally take,
    // the pool ceiling, not the current resolution
    RRScreenSetSizeRange(pScreen, 1, 1, pool_w, pool_h);

    // one crtc plus one output per session monitor, the name rides
    // the session announcement
    uint32_t nouts = x12_bridge_out_count();
    if (!nouts || nouts > X12_RR_MAX_OUTS) {
        return FALSE;
    }
    for (uint32_t o = 0; o < nouts; o++) {
        const struct x12_bridge_out *out = x12_bridge_out_at(o);
        x12_rr_crtc[o] = RRCrtcCreate(pScreen, NULL);
        if (!x12_rr_crtc[o]) {
            return FALSE;
        }
        RRCrtcGammaSetSize(x12_rr_crtc[o], 256);

        const char *name = out && out->name[0] ? out->name : "xanother";
        x12_rr_output[o] = RROutputCreate(pScreen, name, strlen(name), NULL);
        if (!x12_rr_output[o]) {
            return FALSE;
        }
        if (!RROutputSetClones(x12_rr_output[o], NULL, 0) ||
            !RROutputSetCrtcs(x12_rr_output[o], &x12_rr_crtc[o], 1) ||
            !RROutputSetConnection(x12_rr_output[o], RR_Connected)) {
            return FALSE;
        }
    }
    x12_rr_nouts = (int)nouts;
    if (kms_layout) pScrPriv->primaryOutput = x12_rr_output[0];
    x12_rr_outs_gen = x12_bridge_outs_generation();
    x12RRRefreshMode(pScreen, pScreen->width, pScreen->height);
    return TRUE;
}

static Bool
x12CursorOffScreen(ScreenPtr *ppScreen, int *x, int *y)
{
    (void)ppScreen;
    (void)x;
    (void)y;
    return FALSE;
}

static void
x12CrossScreen(ScreenPtr pScreen, Bool entering)
{
    (void)pScreen;
    (void)entering;
}

// the software cursor layer every shadow framebuffer DDX provides to
// the mi pointer code
static miPointerScreenFuncRec x12PointerCursorFuncs = {
    x12CursorOffScreen,
    x12CrossScreen,
    miPointerWarpCursor,
};

static CloseScreenProcPtr x12_saved_close;

static Bool
x12CloseScreen(ScreenPtr pScreen)
{
    for (int i=0; i<X12_PRESENT_QUEUE; i++) {
        if (waits[i].timer) TimerFree(waits[i].timer);
        waits[i].timer = NULL;
    }
    memset(clocks,0,sizeof clocks);
    if (bridge_screen == pScreen) {
        bridge_screen = NULL;
    }
    if (pending_ready) {
        RegionUninit(&pending_damage);
        pending_ready = 0;
        RemoveNotifyFd(x12_bridge_fd());
        pScreen->BlockHandler = saved_block;
    }
    free(fb_bits);
    fb_bits = NULL;
    x12_glamor_close();
    pScreen->CloseScreen = x12_saved_close;
    return (*pScreen->CloseScreen)(pScreen);
}


// copies the damaged rows out of the screen pixmap and pushes them to
// the x12 server; dix renders into the screen pixmap, which after a
// session resize is a fresh backing store and not the fbScreenInit
// buffer, so the source of truth is the pixmap itself and not our
// frame store pointer
static Bool
x12_pump_boxes(ScreenPtr pScreen, RegionPtr rgn)
{
    // a window move or a busy desktop can leave dozens of thin strips
    // in one region, past this count the bounding box is cheaper than
    // every strip: fewer damage messages on the wire and fewer row
    // copies for the same visible result
    enum { X12_PUMP_BOX_MAX = 24 };
    PixmapPtr pix = pScreen->GetScreenPixmap(pScreen);
    uint32_t w = x12_bridge_surface_width();
    uint32_t h = x12_bridge_surface_height();
    uint32_t pitch = w * 4;
    void *pool = NULL;
    x12_bridge_output_pixels(&pool);
    if (!pool) {
        return FALSE;
    }
    if (!pix) {
        return FALSE;
    }
    if (pix->drawable.width != w || pix->drawable.height != h ||
        pScreen->width != (int)w || pScreen->height != (int)h) return FALSE;
    int n = RegionNumRects(rgn);
    BoxPtr boxes = RegionRects(rgn);
    BoxRec pump_bbox;
    if (n > X12_PUMP_BOX_MAX) {
        pump_bbox = *RegionExtents((RegionPtr)rgn);
        boxes = &pump_bbox;
        n = 1;
    }
    if (x12_bridge_dmabuf_active()) {
        // the screen renders into a glamor texture, the scanout reads
        // the linear target top down: the pump blits the damaged boxes
        // into it on the gpu, one blit per box, no row ever crosses
        // the wire
        if (!x12_glamor_target_blit(pScreen, rgn)) return FALSE;
        int fence = x12_glamor_fence();
        if (fence >= 0 && !x12_bridge_fence(fence)) {
            ErrorF("Xx12: cannot send render fence\n");
            return FALSE;
        }
        // the filled buffer goes on the surface, the commit inside the
        // row push shows it and the destination hops to the buffer the
        // server just stopped scanning out
        if (!x12_bridge_dmabuf_pin(x12_glamor_target_current())) return FALSE;
        for (int i = 0; i < n; i++) {
            x12_bridge_damage_rect(boxes[i].x1, boxes[i].y1, boxes[i].x2, boxes[i].y2);
        }
        if (!x12_bridge_commit()) return FALSE;
        x12_glamor_target_flip(rgn);
        return TRUE;
    }
    if (x12_glamor_active && x12_glamor_pump(pix, rgn, pool)) {
        for (int i = 0; i < n; i++) {
            x12_bridge_damage_rect(boxes[i].x1, boxes[i].y1, boxes[i].x2, boxes[i].y2);
        }
        return x12_bridge_commit();
    }
    if (!pix->devPrivate.ptr) {
        return FALSE;
    }
    const unsigned char *bits = pix->devPrivate.ptr;
    int stride = pix->devKind;
    for (int i = 0; i < n; i++) {
        int x0 = boxes[i].x1 < 0 ? 0 : boxes[i].x1;
        int x1 = boxes[i].x2 > (int)w ? (int)w : boxes[i].x2;
        int y0 = boxes[i].y1 < 0 ? 0 : boxes[i].y1;
        int y1 = boxes[i].y2 > (int)h ? (int)h : boxes[i].y2;
        if (x1 <= x0 || y1 <= y0) continue;
        for (int y = y0; y < y1; y++) {
            memcpy((unsigned char *)pool + (size_t)y * pitch + x0 * 4,
                   bits + (size_t)y * stride + x0 * 4, (size_t)(x1 - x0) * 4);
        }
        x12_bridge_damage_rect(x0, y0, x1, y1);
    }
    // one publish per flush: a commit per box shut the gate on the
    // first box and every later box of the flush was silently dropped
    return x12_bridge_commit();
}

static void
x12FlushDamage(ScreenPtr pScreen)
{
    if (pScreen && pending_ready && RegionNotEmpty(&pending_damage) &&
        x12_bridge_gate_open() && x12_pump_boxes(pScreen, &pending_damage)) {
        RegionEmpty(&pending_damage);
        pump_stall_since_ns = 0;
        if (!pump_first_frame_logged) {
            pump_first_frame_logged = 1;
            ErrorF("Xx12: first frame reached the server\n");
        }
    }
}

static void
x12ShadowUpdate(ScreenPtr pScreen, shadowBufPtr pBuf)
{
    // Present copies and compositor updates both arrive as screen damage.
    // Keep their union until the bridge has submitted the new frame.
    RegionUnion(&pending_damage, &pending_damage, DamageRegion(pBuf->pDamage));
    (void)pScreen;
}

// the x12 socket rides the dix main loop through the os notify layer,
// dispatch keeps the release and configure state fresh
static void
x12NotifyFd(int fd, int ready, void *data)
{
    (void)fd;
    (void)ready;
    (void)data;
    if (x12_bridge_dispatch() != 0) {
        if (getenv("X12_NESTED_SESSION")) {
            GiveUp(0);
            return;
        }
        FatalError("Xx12: the X12 server hung up");
    }
    // a configure offer moves the root to the geometry the server
    // actually gave, the fullscreen offer rides here before any mode
    // event and wins over an explicit env geometry too: the rootful
    // contract is the whole output, the env only picks the start size
    if (bridge_screen &&
        x12_rr_outs_gen != x12_bridge_outs_generation()) {
        x12_rr_outs_gen = x12_bridge_outs_generation();
        x12RRUpdateConnections();
        x12RRRefreshMode(bridge_screen,bridge_screen->width,bridge_screen->height);
    }
    if (bridge_screen) {
        uint32_t cw, ch;
        // Fullscreen configure targets one head. KMS X11 spans their union.
        if (x12_bridge_take_configure(&cw, &ch) &&
            !(kms_layout && (x12_bridge_output_control() || x12_bridge_out_count() > 1)) &&
            ((int)cw != bridge_screen->width ||
             (int)ch != bridge_screen->height)) {
            x12ResizeDix(bridge_screen, (int)cw, (int)ch);
            if (!x12_bridge_dmabuf_active()) {
                x12_bridge_resize(cw, ch);
            }
        }
    }
    // the mode event landed in dispatch, a changed output size moves
    // the dix geometry before the next block handler beat; an explicit
    // env geometry stays untouched. the session follows the mode in
    // both directions: a smaller mode shrinks the desktop, otherwise
    // the stale larger frame stays behind with black borders
    if (bridge_screen && !geometry_fixed) {
        uint32_t w, h;
        if (x12_bridge_preferred_size(&w, &h) &&
            ((int)w != bridge_screen->width ||
             (int)h != bridge_screen->height)) {
            x12ResizeDix(bridge_screen, (int)w, (int)h);
            if (!x12_bridge_dmabuf_active()) {
                x12_bridge_resize(w, h);
            }
        }
    }
    // a release event just reopened the gate: a queued resize goes
    // out first, parked damage would copy at the wrong geometry
    // otherwise and the resize would wait forever behind the pump
    if (bridge_screen && x12_bridge_gate_open()) {
        x12_bridge_commit_queued();
    }
}

static void
x12BlockHandler(ScreenPtr screen, void *timeout)
{
    // Shadow accumulates the current X batch in its screen handler. Publishing
    // on a socket wakeup or in a global handler can send the previous region
    // before the new position and the exposed background have been merged.
    screen->BlockHandler = saved_block;
    screen->BlockHandler(screen, timeout);
    saved_block = screen->BlockHandler;
    screen->BlockHandler = x12BlockHandler;
    // the heartbeat flush: requests queued between readable moments of
    // the x12 socket would otherwise wait for data that never comes
    x12_bridge_flush();
    // a resize the gate refused goes out on the first open beat
    x12_bridge_commit_queued();
    x12FlushDamage(bridge_screen);
    x12_pump_watchdog();
    // one shot: a session that never pushed a frame names the fact,
    // the screen stays on the black startup frame otherwise
    if (!pump_first_frame_logged && pending_ready && screen_ready_ns &&
        x12_mono_ns() - screen_ready_ns > 15000000000ll) {
        pump_first_frame_logged = 1;
        ErrorF("Xx12: no frame reached the server in 15 s, the display "
               "keeps the black startup frame\n");
    }
}

// the dix half of a session resize: the same backing pixmap retargets
// onto fresh bits, resized root, randr notification. the x12 commit
// half rides in the client session. a fresh pixmap and a destroy of
// the old one would orphan the sprite cursor damage on a freed
// drawable and segfault the first GetImage in DamageUnregister
// windows still pointing at the retired screen pixmap reattach to
// the new one; the retired pixmap itself is never destroyed, the
// sprite cursor damage and client references keep it alive
static Bool
x12_set_pixmap_visit(WindowPtr window, void *data)
{
    ScreenPtr pScreen = window->drawable.pScreen;

    if (pScreen->GetWindowPixmap(window) == data) {
        pScreen->SetWindowPixmap(window, pScreen->GetScreenPixmap(pScreen));
        return WT_WALKCHILDREN;
    }
    return WT_DONTWALKCHILDREN;
}

// rebuilds the scanout swap chain after a resize or at session start:
// two fresh linear targets, the first one pinned and committed so the
// server holds a complete frame while the pump fills the second one
// beside the live scanout
static Bool
x12_swapchain_rebuild(ScreenPtr pScreen, uint32_t w, uint32_t h)
{
    // the old pair dies with the old geometry: the create call
    // refuses a full table, so a rebuild without the destroy would
    // always fail and the session would walk back to the pool pump
    x12_glamor_target_destroy();
    int fds[2];
    uint32_t strides[2];
    uint64_t mods[2];
    for (int i = 0; i < 2; i++) {
        if (!x12_glamor_target_create(pScreen, w, h, &fds[i], &strides[i], &mods[i])) {
            for (int j = 0; j < i; j++) {
                close(fds[j]);
            }
            x12_glamor_target_destroy();
            x12_bridge_dmabuf_reset();
            return FALSE;
        }
    }
    x12_bridge_dmabuf_reset();
    int s0 = x12_bridge_dmabuf_attach(fds[0], strides[0], mods[0], w, h);
    int s1 = s0 >= 0 ? x12_bridge_dmabuf_attach(fds[1], strides[1], mods[1], w, h)
                     : -1;
    if (s0 < 0 || s1 < 0 || !x12_bridge_dmabuf_show(0)) {
        // the attach owns the fd on every path and closed it already,
        // the only descriptor still ours is the second target when the
        // first attach refused to take it. a second close here would
        // race the number against the next open
        if (s0 < 0) {
            close(fds[1]);
        }
        x12_glamor_target_destroy();
        x12_bridge_dmabuf_reset();
        x12_bridge_resize(w, h);
        return FALSE;
    }
    // the blit destination hops to the second buffer, the first pump
    // frame lands beside the live scanout instead of on top of it
    x12_glamor_target_flip(NULL);
    dmabuf_w = w;
    dmabuf_h = h;
    return TRUE;
}

static Bool
x12ResizeDix(ScreenPtr pScreen, int w, int h)
{
    uint32_t max_w, max_h;

    if (w == pScreen->width && h == pScreen->height) {
        return TRUE;
    }
    x12_bridge_max_size(&max_w, &max_h);
    if (w < 1 || h < 1 || w > (int)max_w || h > (int)max_h) {
        return FALSE;
    }

    SetRootClip(pScreen, ROOT_CLIP_NONE);
    PixmapPtr pix = pScreen->GetScreenPixmap(pScreen);
    shadowRemove(pScreen, pix);
    int copy_w = w < pScreen->width ? w : pScreen->width;
    int copy_h = h < pScreen->height ? h : pScreen->height;

    if (x12_glamor_active) {
        // the screen store is a texture, it cannot retarget in place:
        // a fresh texture takes the frame, the old one retires with
        // every dix reference intact - a destroy would orphan the
        // sprite cursor damage on a freed drawable
        PixmapPtr fresh = pScreen->CreatePixmap(pScreen, w, h,
                                                pScreen->rootDepth,
                                                CREATE_PIXMAP_USAGE_BACKING_PIXMAP);
        if (!fresh) {
            FatalError("Xx12: glamor backing pixmap for %dx%d refused", w, h);
        }
        GCPtr gc = GetScratchGC(pScreen->rootDepth, pScreen);
        if (gc) {
            ValidateGC(&fresh->drawable, gc);
            RegionPtr exposed = gc->ops->CopyArea(&pix->drawable, &fresh->drawable, gc,
                                                  0, 0, copy_w, copy_h, 0, 0);
            if (exposed) RegionDestroy(exposed);
            FreeScratchGC(gc);
        }
        pScreen->SetScreenPixmap(fresh);
        TraverseTree(pScreen->root, x12_set_pixmap_visit, pix);
        pScreen->ResizeWindow(pScreen->root, 0, 0, w, h, NULL);
        shadowAdd(pScreen, fresh, x12ShadowUpdate, NULL, 0, NULL);
        if (cursor_delegated) pScreen->DestroyPixmap(pix);
    } else {
        int bytes_pad = PixmapBytePad(w, 24);
        unsigned char *fresh = calloc((size_t)bytes_pad * h, 1);
        if (!fresh) {
            FatalError("Xx12: frame store for %dx%d refused", w, h);
        }
        for (int row = 0; row < copy_h; row++)
            memcpy(fresh + (size_t)row * bytes_pad,
                   (unsigned char *)fb_bits + (size_t)row * pix->devKind, (size_t)copy_w * 4);
        free(fb_bits);
        fb_bits = (void *)fresh;
        fb_padded_width = bytes_pad / 4;
        // the same pixmap object retargets onto the fresh bits: the
        // sprite damage, the window pixmaps and every dix reference
        // stay valid
        pScreen->ModifyPixmapHeader(pix, w, h, pScreen->rootDepth,
                                    BitsPerPixel(pScreen->rootDepth),
                                    bytes_pad, fb_bits);
        pScreen->ResizeWindow(pScreen->root, 0, 0, w, h, NULL);
        shadowAdd(pScreen, pix, x12ShadowUpdate, NULL, 0, NULL);
    }

    pScreen->width = w;
    pScreen->height = h;
    int dpix = monitorResolution ? monitorResolution : 100;
    pScreen->mmWidth = (w * 25.4) / dpix;
    pScreen->mmHeight = (h * 25.4) / dpix;
    BoxRec box = { 0, 0, w, h };
    pScreen->root->drawable.width = w;
    pScreen->root->drawable.height = h;
    RegionReset(&pScreen->root->winSize, &box);

    SetRootClip(pScreen, ROOT_CLIP_FULL);
    RRScreenSizeNotify(pScreen);
    update_desktop_dimensions();
    // the mode follows the session, xrandr clients re-read the output.
    // the kms control session lists the connector modes here too: a
    // later geometry wave is not guaranteed, the outputs may have been
    // fully described before the screen existed
    x12RRRefreshMode(pScreen, w, h);
    // damage rects of the old geometry mean nothing on the new one,
    // the fresh root paint reopens the whole frame
    RegionReset(&pending_damage, &box);
    if (x12_bridge_dmabuf_active()) {
        // the old scanout buffers die with the old geometry, a fresh
        // pair keeps the direct mode alive and a refusal walks back to
        // the pool pump through the session resize
        if (x12_swapchain_rebuild(pScreen, w, h)) {
            return TRUE;
        }
        x12_bridge_resize((uint32_t)w, (uint32_t)h);
    }
    return TRUE;
}

static Bool
x12RRScreenSetSize(ScreenPtr pScreen, CARD16 width, CARD16 height,
                   CARD32 mmWidth, CARD32 mmHeight)
{
    (void)mmWidth;
    (void)mmHeight;
    if (kms_layout && (width != pScreen->width || height != pScreen->height) &&
        (!x12_bridge_output_control() || !x12_isolate_display_control()))
        return FALSE;
    if (!x12ResizeDix(pScreen, width, height)) {
        return FALSE;
    }
    // the session surface follows the dix geometry, the release gate
    // queues the commit when the server still reads the old frame; the
    // dmabuf mode re-exports inside the dix resize instead
    if (!x12_bridge_dmabuf_active()) {
        x12_bridge_resize((uint32_t)width, (uint32_t)height);
    }
    return TRUE;
}
static Bool
x12RRGetInfo(ScreenPtr pScreen, Rotation *rotations)
{
    if (rotations) {
        *rotations = RR_Rotate_0;
    }
    (void)pScreen;
    return TRUE;
}

static CreateScreenResourcesProcPtr x12_saved_create_res;

static Bool
x12CreateScreenResources(ScreenPtr pScreen)
{
    Bool ret = (*x12_saved_create_res)(pScreen);
    if (!ret) {
        return ret;
    }
    if (x12_glamor_active) {
        // mi just retargeted the screen pixmap onto the cpu store;
        // the glamor run keeps the screen on the gpu instead, the
        // shadow damage then drives the gl readback pump and the cpu
        // bits stay behind as the mi starting pixmap nobody reads
        PixmapPtr tex = pScreen->CreatePixmap(pScreen, pScreen->width,
                                              pScreen->height,
                                              pScreen->rootDepth,
                                              CREATE_PIXMAP_USAGE_BACKING_PIXMAP);
        if (!tex) {
            return FALSE;
        }
        pScreen->SetScreenPixmap(tex);
        // the scanout pair are GBM allocations, the
        // server flips between them on the vblank; the live texture
        // export is unreliable, the drivers snapshot or tile it
        if (!x12_swapchain_rebuild(pScreen, pScreen->width,
                                   pScreen->height)) {
            ErrorF("Xx12: dmabuf target refused, the cpu pump carries the "
                   "screen\n");
        }
    }
    // the screen pixmap exists only after dix ran its resource hook,
    // the shadow layer tracks damage on that pixmap from here on
    if (!shadowAdd(pScreen, pScreen->GetScreenPixmap(pScreen),
                   x12ShadowUpdate, NULL, 0, NULL)) {
        return FALSE;
    }
    return ret;
}

// In delegated mode X12 already knows the physical pointer coordinates.
static Bool cursor_realize(DeviceIntPtr dev, ScreenPtr screen, CursorPtr cursor)
{
    (void)dev; (void)screen; (void)cursor;
    return TRUE;
}
static Bool cursor_init(DeviceIntPtr dev, ScreenPtr screen)
{
    (void)dev; (void)screen;
    return TRUE;
}
static void cursor_cleanup(DeviceIntPtr dev, ScreenPtr screen)
{
    (void)dev; (void)screen;
}
static void cursor_move(DeviceIntPtr dev, ScreenPtr screen, int x, int y)
{
    (void)dev; (void)screen; (void)x; (void)y;
}
static void cursor_set(DeviceIntPtr dev, ScreenPtr screen, CursorPtr cursor, int x, int y)
{
    (void)dev; (void)screen; (void)x; (void)y;
    CursorBitsPtr b = cursor ? cursor->bits : NULL;
    if (!b || !b->width || !b->height || b->emptyMask) {
        x12_bridge_cursor(NULL, 0, 0);
        return;
    }
    uint32_t image[64*64] = {0};
    unsigned side = b->width > b->height ? b->width : b->height;
    if (side < 64) side = 64;
    unsigned pitch = BitmapBytePad(b->width);
    for (unsigned j = 0; j < 64; j++) {
        unsigned sy = j*side/64;
        if (sy >= b->height) break;
        for (unsigned i = 0; i < 64; i++) {
            unsigned sx = i*side/64;
            if (sx >= b->width) break;
            if (b->argb) {
                image[j*64+i] = b->argb[sy*b->width+sx];
            } else {
                unsigned k = sy*pitch + sx/8;
                unsigned bit = BITMAP_BIT_ORDER == LSBFirst ? sx%8 : 7-sx%8;
                if (!(b->mask[k] & (1u << bit))) continue;
                int fg = b->source[k] & (1u << bit);
                unsigned r = fg ? cursor->foreRed : cursor->backRed;
                unsigned g = fg ? cursor->foreGreen : cursor->backGreen;
                unsigned blue = fg ? cursor->foreBlue : cursor->backBlue;
                image[j*64+i] = 0xff000000u | (r>>8)<<16 | (g>>8)<<8 | (blue>>8);
            }
        }
    }
    x12_bridge_cursor(image, b->xhot*64/side, b->yhot*64/side);
}

static miPointerSpriteFuncRec cursor_ops = {
    cursor_realize, cursor_realize, cursor_set, cursor_move, cursor_init, cursor_cleanup
};

static Bool
x12ScreenInit(ScreenPtr pScreen, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    int dpix = monitorResolution ? monitorResolution : 100;
    int bytes_pad = PixmapBytePad(x12_width, 24);
    fb_padded_width = bytes_pad / 4;
    fb_bits = calloc((size_t)bytes_pad * x12_height, 1);
    if (!fb_bits) {
        return FALSE;
    }

    miSetVisualTypesAndMasks(24, (1 << TrueColor), 8, TrueColor,
                             0xff0000, 0x00ff00, 0x0000ff);
    miSetPixmapDepths();

    Bool ret = fbScreenInit(pScreen, fb_bits, x12_width, x12_height,
                            dpix, dpix, fb_padded_width, 32);
    if (!ret) {
        return FALSE;
    }
    fbPictureInit(pScreen, 0, 0);

    // the shadow private key and the screen damage machinery must be
    // alive before shadowAdd runs in the resource hook
    //
    // the order against glamor is load bearing: damage wraps whatever
    // create gc the screen carries at DamageSetup time, so the egl
    // engine must take over the screen first, a glamor install after
    // shadowSetup bypasses every damage report and the frame never
    // pumps
    x12_glamor_init(pScreen);
    // Shadow temporarily unwraps and reinstalls GetImage on every read.
    // Install underneath it so a fallback read cannot lose our hook.
    x12_saved_get_image = pScreen->GetImage;
    pScreen->GetImage = x12GetImage;
    if (!shadowSetup(pScreen)) {
        return FALSE;
    }

    // the dri3 hooks ride on the glamor context, clients render on the
    // gpu as soon as the extension answers an open
    x12_dri3_init(pScreen);

    // randr carries the session resize, both the xrandr client path
    // and the mode driven path land in the same hook
    if (RRScreenInit(pScreen)) {
        rrScrPriv(pScreen);
        uint32_t max_w, max_h;
        x12_bridge_max_size(&max_w, &max_h);
        pScrPriv->rrScreenSetSize = x12RRScreenSetSize;
        pScrPriv->rrGetInfo = x12RRGetInfo;
        pScrPriv->minWidth = 1;
        pScrPriv->minHeight = 1;
        pScrPriv->maxWidth = (CARD16)max_w;
        pScrPriv->maxHeight = (CARD16)max_h;
        if (!x12RandRInit(pScreen)) {
            return FALSE;
        }
        x12PresentInit(pScreen);
    }

    const char *delegate = getenv("X12_BRIDGE_CURSOR");
    if (delegate && !strcmp(delegate, "1") && x12_bridge_cursor_init()) {
        if (!miPointerInitialize(pScreen, &cursor_ops, &x12PointerCursorFuncs, FALSE))
            return FALSE;
        ErrorF("Xx12: cursor delegated to X12\n");
        cursor_delegated = TRUE;
    } else if (!miDCInitialize(pScreen, &x12PointerCursorFuncs)) {
        return FALSE;
    }

    if (x12_bridge_output_setup((uint32_t)x12_width,
                                (uint32_t)x12_height, NULL, NULL) != 0) {
        return FALSE;
    }
    RegionInit(&pending_damage, NullBox, 1);
    pending_ready = 1;
    screen_ready_ns = x12_mono_ns();
    SetNotifyFd(x12_bridge_fd(), x12NotifyFd, X_NOTIFY_READ, NULL);
    saved_block = pScreen->BlockHandler;
    pScreen->BlockHandler = x12BlockHandler;
    x12_saved_create_res = pScreen->CreateScreenResources;
    pScreen->CreateScreenResources = x12CreateScreenResources;
    bridge_screen = pScreen;

    pScreen->blackPixel = 0;
    pScreen->whitePixel = 0xffffff;
    ret = fbCreateDefColormap(pScreen);
    miSetZeroLineBias(pScreen, 0);

    x12_saved_close = pScreen->CloseScreen;
    pScreen->CloseScreen = x12CloseScreen;
    return ret;
}

void
InitOutput(ScreenInfo *screen_info, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    // the bridge session must exist before any X client can talk to
    // us, a missing X12 server is a fatal misconfiguration, not a
    // degraded mode
    const char *sock = getenv("X12_BRIDGE_SOCKET");
    if (!sock || !*sock) {
        FatalError("Xx12: X12_BRIDGE_SOCKET is not set");
    }
    kms_layout = getenv("X12_KMS_LAYOUT") && !strcmp(getenv("X12_KMS_LAYOUT"),"1");
    if (!x12_bridge_start(sock)) {
        FatalError("Xx12: the X12 server at %s refused the handshake",
                   sock);
    }

    // the isolation hooks go in before the first x client can knock
    x12_isolate_init();

    const char *w = getenv("X12_BRIDGE_WIDTH");
    const char *h = getenv("X12_BRIDGE_HEIGHT");
    uint32_t pw, ph;
    if (w && h) {
        x12_width = atoi(w);
        x12_height = atoi(h);
        geometry_fixed = 1;
    } else if (x12_bridge_preferred_size(&pw, &ph)) {
        // no explicit geometry, a rootful session fills the output it
        // learned from the mode event
        x12_width = (int)pw;
        x12_height = (int)ph;
    } else {
        x12_width = X12_DEFAULT_W;
        x12_height = X12_DEFAULT_H;
    }
    if (x12_width <= 0 || x12_height <= 0 ||
        x12_width > 8192 || x12_height > 8192) {
        x12_width = X12_DEFAULT_W;
        x12_height = X12_DEFAULT_H;
    }

    // depth 1 is not optional: dix mints the default stipple as a
    // depth one pixmap, a missing format makes fbValidateGC spin on a
    // zero shift pad forever
    // depth 1 is not optional: dix mints the default stipple as a
    // depth one pixmap, a missing format makes fbValidateGC spin on a
    // zero shift pad forever. the render depths (4, 8, 16) are the
    // cairo alpha masks and 16-bit colors, clients like i3 need them
    // for their text masks, a missing one turns into BadValue on
    // CreatePixmap and tears whole client toolkits down
    int n_formats = 0;
    static const struct {
        int depth;
        int bpp;
    } fmts[] = {
        { 1, 1 }, { 4, 8 }, { 8, 8 }, { 16, 16 }, { 24, 32 }, { 32, 32 },
    };
    for (size_t k = 0; k < sizeof fmts / sizeof *fmts; k++) {
        screen_info->formats[n_formats].depth = fmts[k].depth;
        screen_info->formats[n_formats].bitsPerPixel = fmts[k].bpp;
        screen_info->formats[n_formats].scanlinePad = BITMAP_SCANLINE_PAD;
        n_formats++;
    }

    screen_info->imageByteOrder = IMAGE_BYTE_ORDER;
    screen_info->bitmapScanlineUnit = BITMAP_SCANLINE_UNIT;
    screen_info->bitmapScanlinePad = BITMAP_SCANLINE_PAD;
    screen_info->bitmapBitOrder = BITMAP_BIT_ORDER;
    screen_info->numPixmapFormats = n_formats;

    if (-1 == AddScreen(x12ScreenInit, argc, argv)) {
        FatalError("Xx12: couldn't add the screen");
    }
    // the glvnd glx vendor registers through this callback, no call
    // here means the extension comes up with zero fbconfigs and every
    // glx client dies on "no RGB visual"
    xorgGlxCreateVendor();
    printf("X12-BRIDGE: screen ready\n");
    fflush(stdout);
}

void
ddxGiveUp(enum ExitCode error)
{
    (void)error;
}

void
OsVendorInit(void)
{
}

void
OsVendorFatalError(const char *f, va_list args)
{
    (void)f;
    (void)args;
}

void
ddxUseMsg(void)
{
}

void
ddxInputThreadInit(void)
{
    // armed before dix knows our devices, stays empty until the input
    // wave routes seat events through the thread
}

int
ddxProcessArgument(int argc, char *argv[], int i)
{
    (void)argc;
    (void)argv;
    (void)i;
    // everything is env driven for now, the os layer owns the standard
    // display and auth arguments
    return 0;
}
