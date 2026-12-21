// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT

#include "windows.h"
#include "x12_protocol.h"

#include <string.h>

// placement policy for toplevels: a diagonal cascade starting at 32,32
// with a 24 pixel stride, so overlapping windows always expose their top
// left corner and window N is visually distinguishable from window N-1
#define TOPLEVEL_ORIGIN 32
#define TOPLEVEL_STRIDE 24

static struct x12_winview views[X12_MAX_VIEWS];
static int n_views;
static uint32_t out_w, out_h;
static int dirty;
static struct x12_winview before[X12_MAX_VIEWS];

void x12_windows_init(void) {
    memset(views, 0, sizeof views);
    n_views = 0;
    dirty = 1;
}

void x12_windows_set_output(uint32_t w, uint32_t h) {
    out_w = w;
    out_h = h;
}

void x12_windows_output(uint32_t *w, uint32_t *h) {
    *w = out_w;
    *h = out_h;
}

static void mark_dirty(void) {
    dirty = 1;
}

int x12_windows_take_dirty(x12_damage_fn damage) {
    // Structural changes invalidate indices and already force a full paint.
    if (!dirty) {
        for (int i = 0; i < n_views; i++) {
            const struct x12_winview *a = &before[i], *b = &views[i];
            if (!a->used) continue;
            damage(a->x, a->y, a->width, a->height);
            damage(b->x, b->y, b->width, b->height);
        }
    }
    memset(before, 0, sizeof before);
    int d = dirty;
    dirty = 0;
    return d;
}

int x12_windows_count(void) {
    return n_views;
}

const struct x12_winview *x12_windows_at(int i) {
    if (i < 0 || i >= n_views) {
        return 0;
    }
    return &views[i];
}

int x12_windows_add(struct x12_conn *c, uint32_t surface_id,
                    int32_t x, int32_t y, uint32_t w, uint32_t h,
                    int is_popup) {
    if (n_views >= X12_MAX_VIEWS) {
        return -1;
    }
    int index = n_views;
    if (!is_popup) {
        for (int i = 0; i < n_views; ++i) {
            if (views[i].is_popup) { index = i; break; }
        }
        if (index < n_views)
            memmove(&views[index + 1], &views[index],
                    (size_t)(n_views - index) * sizeof views[0]);
    }
    struct x12_winview *v = &views[index];
    memset(v, 0, sizeof *v);
    v->used = 1;
    v->client = c;
    v->surface_id = surface_id;
    v->x = x;
    v->y = y;
    v->width = w;
    v->height = h;
    v->nat_w = w;
    v->nat_h = h;
    v->is_popup = is_popup;
    mark_dirty();
    n_views++;
    return index;
}

int x12_windows_find(struct x12_conn *c, uint32_t surface_id) {
    for (int i = 0; i < n_views; i++) {
        if (views[i].used && views[i].client == c &&
            views[i].surface_id == surface_id) {
            return i;
        }
    }
    return -1;
}

int x12_windows_top_at(int32_t x, int32_t y) {
    for (int i = n_views - 1; i >= 0; i--) {
        const struct x12_winview *v = &views[i];
        if (!v->used) {
            continue;
        }
        int64_t dx = (int64_t)x - v->x;
        int64_t dy = (int64_t)y - v->y;
        if (dx >= 0 && dy >= 0 && dx < v->width && dy < v->height) {
            return i;
        }
    }
    return -1;
}

void x12_windows_raise_toplevel(int idx) {
    if (idx < 0 || idx >= n_views || views[idx].is_popup) {
        return;
    }
    // find the last toplevel slot, popups always stay above every toplevel
    int last_top = -1;
    for (int i = 0; i < n_views; i++) {
        if (views[i].used && !views[i].is_popup) {
            last_top = i;
        }
    }
    if (last_top < 0 || last_top == idx) {
        return;
    }
    struct x12_winview moved = views[idx];
    for (int i = idx; i < last_top; i++) {
        views[i] = views[i + 1];
    }
    views[last_top] = moved;
    mark_dirty();
}

// removal closes the gap so the array order stays the z order
void x12_windows_remove(int idx) {
    if (idx < 0 || idx >= n_views) {
        return;
    }
    for (int i = idx; i + 1 < n_views; i++) {
        views[i] = views[i + 1];
    }
    n_views--;
    memset(&views[n_views], 0, sizeof views[n_views]);
    mark_dirty();
}

void x12_windows_remove_client(struct x12_conn *c) {
    for (int i = n_views - 1; i >= 0; i--) {
        if (views[i].client == c) {
            x12_windows_remove(i);
        }
    }
}

void x12_windows_update(int idx, int32_t x, int32_t y, uint32_t w,
                        uint32_t h) {
    if (idx < 0 || idx >= n_views) {
        return;
    }
    struct x12_winview *v = &views[idx];
    if (v->x == x && v->y == y && v->width == w && v->height == h) {
        return;
    }
    if (!dirty && !before[idx].used) before[idx] = *v;
    v->x = x;
    v->y = y;
    v->width = w;
    v->height = h;
    // the natural size only grows, a clamped commit shrinks the view
    // but must not shrink the growth offer
    if (w > v->nat_w) {
        v->nat_w = w;
    }
    if (h > v->nat_h) {
        v->nat_h = h;
    }
}

void x12_windows_place_toplevel(int32_t *x, int32_t *y) {
    // Reuse a vacant cascade position after a window is removed.
    for (int slot = 0; slot <= X12_MAX_VIEWS; ++slot) {
        int32_t p = TOPLEVEL_ORIGIN + TOPLEVEL_STRIDE * slot;
        if ((out_w && (uint64_t)p + 32 > out_w) ||
            (out_h && (uint64_t)p + 32 > out_h)) break;
        int occupied = 0;
        for (int i = 0; i < n_views; ++i)
            if (!views[i].is_popup && views[i].x == p && views[i].y == p) occupied = 1;
        if (!occupied) { *x = p; *y = p; return; }
    }
    *x = *y = TOPLEVEL_ORIGIN;
}

void x12_windows_place_fullscreen(int idx, int on, int32_t ox, int32_t oy) {
    if (idx < 0 || idx >= n_views || views[idx].is_popup) {
        return;
    }
    // fullscreen pins the view to its output origin so the surface
    // covers the mode exactly; leaving returns to the cascade spot the
    // placement policy hands out today. a commit re-pins a fullscreen
    // view every frame, an unchanged pin must not dirty the stack
    int32_t nx = views[idx].x, ny = views[idx].y;
    if (on) {
        nx = ox;
        ny = oy;
    } else {
        x12_windows_place_toplevel(&nx, &ny);
    }
    x12_windows_update(idx, nx, ny, views[idx].width, views[idx].height);
}

void x12_windows_place_popup(int32_t rect_x, int32_t rect_y,
                             uint32_t rect_w, uint32_t rect_h,
                             uint32_t anchor, uint32_t gravity,
                             int32_t off_x, int32_t off_y,
                             uint32_t pop_w, uint32_t pop_h,
                             const struct x12_winview *parent,
                             int32_t *x, int32_t *y) {
    // anchor point on the anchor rect, parent local coordinates
    int64_t ax = rect_x;
    int64_t ay = rect_y;
    if (anchor == X12_POSITIONER_ANCHOR_KIND_RIGHT) {
        ax += (int64_t)rect_w;
    } else if (anchor == X12_POSITIONER_ANCHOR_KIND_LEFT) {
        ax += 0;
    } else if (anchor == X12_POSITIONER_ANCHOR_KIND_BOTTOM) {
        ay += (int64_t)rect_h;
        ax += (int64_t)(rect_w / 2);
    } else if (anchor == X12_POSITIONER_ANCHOR_KIND_TOP) {
        ax += (int64_t)(rect_w / 2);
    } else {                  // center or none
        ax += (int64_t)(rect_w / 2);
        ay += (int64_t)(rect_h / 2);
    }
    // gravity names the direction the popup expands toward
    int64_t px = ax;
    int64_t py = ay;
    if (gravity == X12_POSITIONER_ANCHOR_KIND_RIGHT) {
        px = ax;
    } else if (gravity == X12_POSITIONER_ANCHOR_KIND_LEFT) {
        px = ax - (int64_t)pop_w;
    } else if (gravity == X12_POSITIONER_ANCHOR_KIND_BOTTOM) {
        py = ay;
        px = ax - (int64_t)(pop_w / 2);
    } else if (gravity == X12_POSITIONER_ANCHOR_KIND_TOP) {
        py = ay - (int64_t)pop_h;
        px = ax - (int64_t)(pop_w / 2);
    } else {
        px = ax - (int64_t)(pop_w / 2);
        py = ay - (int64_t)(pop_h / 2);
    }
    px += off_x;
    py += off_y;
    // parent local becomes global, the parent position is the view origin
    px += parent->x;
    py += parent->y;
    // clamp into the output so menus never render off screen
    if (out_w && px + (int64_t)pop_w > (int64_t)out_w) {
        px = (int64_t)out_w - (int64_t)pop_w;
    }
    if (out_h && py + (int64_t)pop_h > (int64_t)out_h) {
        py = (int64_t)out_h - (int64_t)pop_h;
    }
    if (px < 0) {
        px = 0;
    }
    if (py < 0) {
        py = 0;
    }
    // No output may be configured yet. Keep the public int32 coordinates representable.
    if (px > INT32_MAX) px = INT32_MAX;
    if (py > INT32_MAX) py = INT32_MAX;
    *x = (int32_t)px;
    *y = (int32_t)py;
}
