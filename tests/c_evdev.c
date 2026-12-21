// SPDX-License-Identifier: MIT
#include <assert.h>
#include <limits.h>
#include <string.h>
#include "../src/input/source_evdev.c"
static struct x12_input_event captured[16];
static int captured_n;
static int32_t latest_x, latest_y;
static uint64_t latest_serial;
void x12_input_push(const struct x12_input_event *event) {
    captured[captured_n++] = *event;
    if (event->kind == IN_MOTION) { latest_x = event->x; latest_y = event->y; ++latest_serial; }
}
uint64_t x12_input_latest_position(int32_t *x, int32_t *y) { *x = latest_x; *y = latest_y; return latest_serial; }
void x12_windows_output(uint32_t *w, uint32_t *h) { *w = 100; *h = 100; }
int x12_input_enum(const char *ename, const char *symbol, uint32_t *out) {
    (void)ename; (void)symbol; *out = 0; return 0;
}
static void input(struct x12_evdev *d, uint16_t type, uint16_t code, int value) {
    struct input_event event = {.type = type, .code = code, .value = value};
    feed(d, &event);
}
int main(void) {
    struct x12_evdev a = {0}, b = {0};
    input(&a, EV_REL, REL_X, 3);
    input(&b, EV_REL, REL_X, 7);
    input(&a, EV_SYN, SYN_REPORT, 0);
    input(&b, EV_SYN, SYN_REPORT, 0);
    assert(captured_n == 2 && captured[0].dx == 3 * 256 && captured[1].dx == 7 * 256);
    n_devs = 2; devs[0] = a; devs[1] = b;
    devs[0].rel_x = 10; devs[1].rel_y = -5; devs[1].abs_dirty = 1;
    x12_evdev_reset();
    assert(!devs[0].rel_x && !devs[1].rel_y && !devs[1].abs_dirty);
    a.has_abs = 1; a.abs_dirty = 1; a.abs_x_min = 10; a.abs_x_max = 10;
    push_abs_motion(&a);
    assert(captured_n == 2 && !a.abs_dirty);
    a.abs_x_min = INT32_MIN; a.abs_x_max = INT32_MAX;
    a.abs_y_min = INT32_MIN; a.abs_y_max = INT32_MAX;
    a.cur_x = INT32_MAX; a.cur_y = INT32_MIN;
    push_abs_motion(&a);
    assert(captured_n == 3 && captured[2].x == 99 && captured[2].y == 0);
    assert(add_saturated(INT32_MAX, 1) == INT32_MAX);
    assert(add_saturated(INT32_MIN, -1) == INT32_MIN);
    captured_n = 0;
    input(&a, EV_REL, REL_WHEEL, 1);
    assert(captured_n == 1 && captured[0].kind == IN_AXIS && captured[0].value == -256);
    input(&a, EV_KEY, BTN_TOUCH, 1);
    assert(captured_n == 1);
    captured_n = 0;
    n_devs = 2;
    memset(devs, 0, sizeof devs);
    input(&devs[0], EV_KEY, KEY_LEFTCTRL, 1);
    input(&devs[1], EV_KEY, KEY_LEFTCTRL, 1);
    assert(captured_n == 1 && captured[0].pressed);
    release_device(&devs[0]);
    assert(captured_n == 1);
    release_device(&devs[1]);
    assert(captured_n == 2 && !captured[1].pressed);
    int ends[2]; assert(pipe(ends) == 0);
    n_devs = 1; memset(&devs[0], 0, sizeof devs[0]); devs[0].fd = ends[0];
    devs[0].rel_x = 9;
    close(ends[1]);
    struct pollfd p = {.fd = ends[0], .revents = POLLHUP};
    x12_evdev_pump(&p, 1);
    assert(n_devs == 0);
    return 0;
}
