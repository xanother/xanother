// SPDX-License-Identifier: MIT
#ifndef X12_REGION_H
#define X12_REGION_H
#include "state.h"

static inline int64_t right_edge(struct x12_rect r) { return (int64_t)r.x + r.w; }
static inline int64_t bottom_edge(struct x12_rect r) { return (int64_t)r.y + r.h; }

static inline int intersect(struct x12_rect a, struct x12_rect b, struct x12_rect *out) {
    int32_t x = a.x > b.x ? a.x : b.x, y = a.y > b.y ? a.y : b.y;
    int64_t r = right_edge(a) < right_edge(b) ? right_edge(a) : right_edge(b);
    int64_t d = bottom_edge(a) < bottom_edge(b) ? bottom_edge(a) : bottom_edge(b);
    if (r <= x || d <= y) return 0;
    *out = (struct x12_rect){x, y, r-x, d-y};
    return 1;
}

// All inputs have been clipped to the canvas. Restart after growing
// the bounding box, since it may now touch an earlier rectangle.
static inline int merge_damage(struct x12_rect *list, int n, int cap, struct x12_rect a) {
    for (int i = 0; i < n;) {
        struct x12_rect b = list[i], overlap;
        if (!intersect(a, b, &overlap)) {
            i++;
            continue;
        }
        int64_t r = right_edge(a) > right_edge(b) ? right_edge(a) : right_edge(b);
        int64_t d = bottom_edge(a) > bottom_edge(b) ? bottom_edge(a) : bottom_edge(b);
        if (b.x < a.x) a.x = b.x;
        if (b.y < a.y) a.y = b.y;
        a.w = r - a.x;
        a.h = d - a.y;
        list[i] = list[--n];
        i = 0;
    }
    if (n == cap) return -1;
    list[n] = a;
    return n + 1;
}

#define MAX_PIECES 16
struct pieces {
    int n;
    struct x12_rect r[MAX_PIECES];
};

// Remove only pixels guaranteed to be overwritten. On fragmentation
// keep the previous region, so the worst case is extra overdraw.
static inline void occlude(struct pieces *p, struct x12_rect cover) {
    struct pieces next = {0};
    for (int i = 0; i < p->n; i++) {
        struct x12_rect a = p->r[i], b;
        if (!intersect(a, cover, &b)) {
            if (next.n == MAX_PIECES) return;
            next.r[next.n++] = a;
            continue;
        }
        struct x12_rect part[] = {
            {a.x, a.y, a.w, b.y-a.y},
            {a.x, bottom_edge(b), a.w, bottom_edge(a)-bottom_edge(b)},
            {a.x, b.y, b.x-a.x, b.h},
            {right_edge(b), b.y, right_edge(a)-right_edge(b), b.h}
        };
        for (int j = 0; j < 4; j++) {
            if (!part[j].w || !part[j].h) continue;
            if (next.n == MAX_PIECES) return;
            next.r[next.n++] = part[j];
        }
    }
    *p = next;
}
#endif
