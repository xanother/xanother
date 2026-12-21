// SPDX-License-Identifier: MIT
#include "cpu.h"
#include "windows.h"
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void fill(void) {
    uint32_t fb[16] = {0};
    struct x12_rect r = {INT32_MAX, 0, 1, 1};
    x12_cpu_fill(fb, 4, 4, &r, 1);
    for (int i = 0; i < 16; ++i) assert(fb[i] == 0);
    r = (struct x12_rect){INT32_MIN, INT32_MIN, UINT32_MAX, UINT32_MAX};
    x12_cpu_fill(fb, 4, 4, &r, 2);
    for (int i = 0; i < 16; ++i) assert(fb[i] == 2);
    r = (struct x12_rect){-1, -1, 2, 2};
    x12_cpu_fill(fb, 4, 4, &r, 3);
    assert(fb[0] == 3 && fb[1] == 2 && fb[4] == 2);
}
static void hit(void) {
    x12_windows_init();
    x12_windows_add(NULL, 1, INT32_MIN, INT32_MIN, UINT32_MAX, UINT32_MAX, 0);
    assert(x12_windows_top_at(0, 0) == 0);
    assert(x12_windows_top_at(INT32_MAX, 0) == -1);
    assert(x12_windows_top_at(0, INT32_MAX) == -1);
}
static void popup(void) {
    struct x12_winview parent = {.x=100, .y=100};
    int32_t x, y;
    x12_windows_set_output(640, 480);
    x12_windows_place_popup(INT32_MAX, INT32_MAX, UINT32_MAX, UINT32_MAX,
                           5, 5, INT32_MAX, INT32_MAX, 20, 20, &parent, &x, &y);
    assert(x == 620 && y == 460);
    x12_windows_place_popup(INT32_MIN, INT32_MIN, 1, 1, 4, 4,
                           INT32_MIN, INT32_MIN, 20, 20, &parent, &x, &y);
    assert(x == 0 && y == 0);
    x12_windows_place_popup(0, 0, 1, 1, 0, 0, 0, 0,
                           UINT32_MAX, UINT32_MAX, &parent, &x, &y);
    assert(x == 0 && y == 0);
}
static void popup_stacking(void) {
    x12_windows_init();
    assert(x12_windows_add(NULL, 1, 0, 0, 20, 20, 0) == 0);
    assert(x12_windows_add(NULL, 2, 0, 0, 20, 20, 1) == 1);
    assert(x12_windows_add(NULL, 3, 0, 0, 20, 20, 0) == 1);
    assert(x12_windows_at(2)->surface_id == 2);
    assert(x12_windows_top_at(1, 1) == 2);
    x12_windows_init();
    x12_windows_set_output(640, 480);
    int32_t x, y;
    for (uint32_t id = 1; id <= 3; ++id) {
        x12_windows_place_toplevel(&x, &y);
        x12_windows_add(NULL, id, x, y, 20, 20, 0);
    }
    x12_windows_remove(1);
    x12_windows_place_toplevel(&x, &y);
    assert(x == 56 && y == 56);
}
int main(int argc, char **argv) {
    if (argc == 1 || !strcmp(argv[1], "fill")) fill();
    if (argc == 1 || !strcmp(argv[1], "hit")) hit();
    if (argc == 1 || !strcmp(argv[1], "popup")) popup();
    if (argc == 1 || !strcmp(argv[1], "popup")) popup_stacking();
    puts("geometry: PASS");
    return 0;
}
