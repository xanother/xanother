// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include "../src/input/source_libinput.c"
static int resets, suspends, resumes, event_count;
static int32_t axis_values[8];
static int32_t latest_x, latest_y;
static uint64_t latest_serial;
static double wheel;
static uint32_t output_w = 100, output_h = 100;
int x12_seat_input_open(const char *path, int flags) {
    (void)path; (void)flags; errno = ENOENT; return -1;
}
void x12_evdev_reset(void) { ++resets; }
void x12_windows_output(uint32_t *w, uint32_t *h) { *w = output_w; *h = output_h; }
int x12_input_enum(const char *name, const char *symbol, uint32_t *out) {
    (void)name; *out = !strcmp(symbol, "horizontal-scroll"); return 0;
}
void x12_input_push(const struct x12_input_event *event) {
    axis_values[event_count++] = event->value;
    if (event->kind == IN_MOTION) { latest_x = event->x; latest_y = event->y; ++latest_serial; }
}
uint64_t x12_input_latest_position(int32_t *x, int32_t *y) { *x = latest_x; *y = latest_y; return latest_serial; }
int __wrap_libinput_event_pointer_has_axis(struct libinput_event_pointer *p, enum libinput_pointer_axis a) {
    (void)p; return a == LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL;
}
double __wrap_libinput_event_pointer_get_absolute_x_transformed(struct libinput_event_pointer *p, uint32_t w) {
    (void)p; (void)w; return 20;
}
double __wrap_libinput_event_pointer_get_absolute_y_transformed(struct libinput_event_pointer *p, uint32_t h) {
    (void)p; (void)h; return 30;
}
#ifdef X12_HAVE_LIBINPUT_SCROLL_V120
double __wrap_libinput_event_pointer_get_scroll_value_v120(struct libinput_event_pointer *p, enum libinput_pointer_axis a) {
    (void)p; (void)a; return wheel;
}
double __wrap_libinput_event_pointer_get_scroll_value(struct libinput_event_pointer *p, enum libinput_pointer_axis a) {
    (void)p; (void)a; return wheel;
}
#else
enum libinput_pointer_axis_source __wrap_libinput_event_pointer_get_axis_source(struct libinput_event_pointer *p) {
    (void)p; return LIBINPUT_POINTER_AXIS_SOURCE_WHEEL;
}
double __wrap_libinput_event_pointer_get_axis_value_discrete(struct libinput_event_pointer *p, enum libinput_pointer_axis a) {
    (void)p; (void)a; return wheel;
}
double __wrap_libinput_event_pointer_get_axis_value(struct libinput_event_pointer *p, enum libinput_pointer_axis a) {
    (void)p; (void)a; return wheel;
}
#endif
void __wrap_libinput_suspend(struct libinput *l) { (void)l; ++suspends; }
int __wrap_libinput_resume(struct libinput *l) { (void)l; ++resumes; return 0; }
int main(void) {
    assert(open_restricted("/missing-device", 0, NULL) == -ENOENT);
    struct libinput_event_pointer *event = (struct libinput_event_pointer *)(uintptr_t)1;
#ifdef X12_HAVE_LIBINPUT_SCROLL_V120
    wheel = 120.0 / 512.0;
#else
    wheel = 1.0 / 512.0;
#endif
    push_axis(event, LIBINPUT_EVENT_POINTER_SCROLL_WHEEL);
    push_axis(event, LIBINPUT_EVENT_POINTER_SCROLL_WHEEL);
    assert(event_count == 1 && axis_values[0] == 1 && scroll_fraction[0] == 0.0);
    wheel = -wheel;
    push_axis(event, LIBINPUT_EVENT_POINTER_SCROLL_WHEEL);
    push_axis(event, LIBINPUT_EVENT_POINTER_SCROLL_WHEEL);
    assert(event_count == 2 && axis_values[1] == -1 && scroll_fraction[0] == 0.0);
    wheel = NAN;
    push_axis(event, LIBINPUT_EVENT_POINTER_SCROLL_WHEEL);
    assert(event_count == 2);
    output_w = 0;
    push_abs_motion(event);
    assert(event_count == 2);
    output_w = 100;
    push_abs_motion(event);
    assert(event_count == 3 && px == 20 && py == 30);
    // Another input source moved the shared pointer in the meantime.
    latest_x = 70; latest_y = 40; ++latest_serial;
    push_rel_motion(1, 2, 1, 2);
    assert(event_count == 4 && px == 71 && py == 42);
    struct libinput_device *first = (struct libinput_device *)(uintptr_t)2;
    struct libinput_device *second = (struct libinput_device *)(uintptr_t)3;
    assert(accept_device_key(first, KEY_LEFTCTRL, 1));
    assert(!accept_device_key(second, KEY_LEFTCTRL, 1));
    release_device_keys(first);
    assert(event_count == 4);
    release_device_keys(second);
    assert(event_count == 5);
    li = (struct libinput *)(uintptr_t)1; li_running = 1;
    centered = 1; px = 23; py = 42; scroll_fraction[0] = 0.3; chord.modifiers = 1;
    x12_input_active(0);
    assert(resets == 1 && suspends == 1 && !li_running && centered && px == 23 && py == 42);
    assert(scroll_fraction[0] == 0 && chord.modifiers == 0);
    x12_input_active(1);
    assert(resumes == 1 && li_running);
    return 0;
}
