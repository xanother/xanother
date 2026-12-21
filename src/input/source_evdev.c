// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT

// evdev input source, backend independent on purpose: seat managers hand
// input fds to the compositor process, the output backend stays output
// only. the decoder understands the small subset of the evdev grammar the
// skeleton needs, relative pointers, absolute pointers from touchpads,
// the first three buttons and plain keys, everything else is ignored.
// linux evdev codes are the protocol key codes, so no translation table
// exists anywhere in the server

#include "source.h"

#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/input.h>

#include "input.h"
#include "escape.h"
#include "windows.h"

struct x12_evdev {
    int fd;
    // absolute devices report their own coordinate range, relative
    // devices leave has_abs clear and accumulate deltas instead
    int has_abs;
    int32_t abs_x_min, abs_x_max, abs_y_min, abs_y_max;
    int32_t cur_x, cur_y;
    int32_t rel_x, rel_y;
    int abs_dirty;
    uint8_t down[KEY_MAX + 1];
};

static struct x12_evdev devs[X12_EVDEV_MAX];
static int n_devs;
static struct x12_escape chord;
static uint64_t position_serial;
static void release_device(struct x12_evdev *device);

// Device state is touched by the single-threaded server input loop. Deltas
// belong to one device's SYN_REPORT, even if several devices interleave.
static int32_t add_saturated(int32_t a, int32_t b) {
    int64_t value = (int64_t)a + b;
    if (value > INT32_MAX) return INT32_MAX;
    if (value < INT32_MIN) return INT32_MIN;
    return (int32_t)value;
}

void x12_evdev_reset(void) {
    memset(&chord, 0, sizeof chord);
    for (int i = 0; i < n_devs; ++i) {
        release_device(&devs[i]);
        devs[i].rel_x = devs[i].rel_y = 0;
        devs[i].abs_dirty = 0;
    }
}

int x12_evdev_add(const char *path) {
    if (n_devs >= X12_EVDEV_MAX) {
        return -1;
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    struct x12_evdev *d = &devs[n_devs];
    memset(d, 0, sizeof *d);
    d->fd = fd;
    struct input_absinfo ax, ay;
    if (ioctl(fd, EVIOCGABS(ABS_X), &ax) == 0 &&
        ioctl(fd, EVIOCGABS(ABS_Y), &ay) == 0 && ax.maximum > ax.minimum &&
        ay.maximum > ay.minimum) {
        d->has_abs = 1;
        d->abs_x_min = ax.minimum;
        d->abs_x_max = ax.maximum;
        d->abs_y_min = ay.minimum;
        d->abs_y_max = ay.maximum;
        d->cur_x = ax.minimum;
        d->cur_y = ay.minimum;
    }
    n_devs++;
    return 0;
}

int x12_evdev_fill(struct pollfd *pfds, int max) {
    int n = n_devs < max ? n_devs : max;
    for (int i = 0; i < n; i++) {
        pfds[i].fd = devs[i].fd;
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
    }
    return n;
}

static void push_motion(struct x12_evdev *d) {
    if (d->rel_x == 0 && d->rel_y == 0) {
        return;
    }
    // the pointer starts at the output center and accumulates deltas,
    // relative devices carry no absolute notion of position
    static int centered;
    static int32_t px, py;
    int32_t latest_x, latest_y;
    uint64_t latest = x12_input_latest_position(&latest_x, &latest_y);
    if (latest && latest != position_serial) {
        px = latest_x;
        py = latest_y;
        centered = 1;
    }
    if (!centered) {
        uint32_t w, h;
        x12_windows_output(&w, &h);
        px = (int32_t)(w / 2);
        py = (int32_t)(h / 2);
        centered = 1;
    }
    px = add_saturated(px, d->rel_x);
    py = add_saturated(py, d->rel_y);
    uint32_t w, h;
    x12_windows_output(&w, &h);
    if (px < 0) {
        px = 0;
    }
    if (py < 0) {
        py = 0;
    }
    if (w && px >= (int32_t)w) {
        px = (int32_t)w - 1;
    }
    if (h && py >= (int32_t)h) {
        py = (int32_t)h - 1;
    }
    struct x12_input_event e;
    memset(&e, 0, sizeof e);
    e.kind = IN_MOTION;
    e.x = px;
    e.y = py;
    e.dx = x12_delta_fixed(d->rel_x);
    e.dy = x12_delta_fixed(d->rel_y);
    e.relative = 1;
    d->rel_x = d->rel_y = 0;
    x12_input_push(&e);
    position_serial = x12_input_latest_position(&latest_x, &latest_y);
}

// absolute devices carry their own position, the output range maps
// linearly onto it; int64 because a wide sensor range times a wide
// output overflows int32 before the division brings it back
static void push_abs_motion(struct x12_evdev *d) {
    uint32_t w, h;
    x12_windows_output(&w, &h);
    int64_t range_x = (int64_t)d->abs_x_max - d->abs_x_min;
    int64_t range_y = (int64_t)d->abs_y_max - d->abs_y_min;
    if (!w || !h || range_x <= 0 || range_y <= 0) {
        d->abs_dirty = 0;
        return;
    }
    int64_t offset_x = (int64_t)d->cur_x - d->abs_x_min;
    int64_t offset_y = (int64_t)d->cur_y - d->abs_y_min;
    if (offset_x < 0) offset_x = 0;
    if (offset_x > range_x) offset_x = range_x;
    if (offset_y < 0) offset_y = 0;
    if (offset_y > range_y) offset_y = range_y;
    // Both factors fit uint32, so their unsigned product fits uint64.
    uint64_t x = (uint64_t)offset_x * (w - 1) / (uint64_t)range_x;
    uint64_t y = (uint64_t)offset_y * (h - 1) / (uint64_t)range_y;
    if (x > INT32_MAX) x = INT32_MAX;
    if (y > INT32_MAX) y = INT32_MAX;
    d->abs_dirty = 0;
    struct x12_input_event e;
    memset(&e, 0, sizeof e);
    e.kind = IN_MOTION;
    e.x = (int32_t)x;
    e.y = (int32_t)y;
    x12_input_push(&e);
}

// button indices follow the x11 numbering the protocol adopted,
// 1 left, 2 right, 3 middle
static void push_button(uint16_t code, int32_t value) {
    uint32_t button = 0;
    if (code == BTN_LEFT) {
        button = 1;
    } else if (code == BTN_RIGHT) {
        button = 2;
    } else if (code == BTN_MIDDLE) {
        button = 3;
    } else {
        return;
    }
    struct x12_input_event e;
    memset(&e, 0, sizeof e);
    e.kind = IN_BUTTON;
    e.code = button;
    e.pressed = value != 0;
    x12_input_push(&e);
}

static void push_key(uint16_t code, int32_t value) {
    if (value == 2) {
        // autorepeat belongs to the keyboard model, not to the decoder
        return;
    }
    static int emergency_enabled = -1;
    if (emergency_enabled < 0) emergency_enabled = getenv("X12_GDM_SESSION") != NULL;
    if (emergency_enabled && x12_escape_key(&chord, code, value != 0)) {
        fprintf(stderr, "seat: emergency exit from physical keyboard\n");
        raise(SIGTERM);
        return;
    }
    struct x12_input_event e;
    memset(&e, 0, sizeof e);
    e.kind = IN_KEY;
    e.code = code;
    e.pressed = value != 0;
    x12_input_push(&e);
}

static int held_elsewhere(const struct x12_evdev *device, unsigned code) {
    for (int i = 0; i < n_devs; ++i)
        if (&devs[i] != device && devs[i].down[code]) return 1;
    return 0;
}

static void release_device(struct x12_evdev *device) {
    for (unsigned code = 0; code <= KEY_MAX; ++code) {
        if (!device->down[code]) continue;
        device->down[code] = 0;
        if (held_elsewhere(device, code)) continue;
        if (code == BTN_LEFT || code == BTN_RIGHT || code == BTN_MIDDLE)
            push_button(code, 0);
        else
            push_key(code, 0);
    }
}

// wheel notches map to one fixed24p8 unit per click, positive is down
// for the vertical wheel and right for the horizontal one, the same
// direction convention the protocol axis events document
static uint32_t ax_vertical, ax_horizontal;
static int ax_resolved;

static void push_axis(uint16_t code, int32_t value) {
    // the axis_kind enum values resolve once from the generated tables,
    // missing symbols are a build defect and drop the event
    if (!ax_resolved) {
        if (x12_input_enum("axis_kind", "vertical-scroll", &ax_vertical) != 0 ||
            x12_input_enum("axis_kind", "horizontal-scroll", &ax_horizontal) != 0) {
            return;
        }
        ax_resolved = 1;
    }
    struct x12_input_event e;
    memset(&e, 0, sizeof e);
    e.kind = IN_AXIS;
    if (code == REL_WHEEL) {
        e.axis = ax_vertical;
        e.value = x12_delta_fixed(value == INT32_MIN ? INT32_MAX : -value);
    } else if (code == REL_HWHEEL) {
        e.axis = ax_horizontal;
        e.value = x12_delta_fixed(value);
    } else {
        return;
    }
    x12_input_push(&e);
}

static void feed(struct x12_evdev *d, const struct input_event *ev) {
    switch (ev->type) {
    case EV_REL:
        if (ev->code == REL_X) {
            d->rel_x = add_saturated(d->rel_x, ev->value);
        } else if (ev->code == REL_Y) {
            d->rel_y = add_saturated(d->rel_y, ev->value);
        } else if (ev->code == REL_WHEEL || ev->code == REL_HWHEEL) {
            push_axis(ev->code, ev->value);
        }
        break;
    case EV_ABS:
        if (!d->has_abs) {
            break;
        }
        if (ev->code == ABS_X) {
            d->cur_x = ev->value;
            d->abs_dirty = 1;
        } else if (ev->code == ABS_Y) {
            d->cur_y = ev->value;
            d->abs_dirty = 1;
        }
        break;
    case EV_KEY:
        if (ev->code == BTN_TOUCH) {
            // Contact alone is not a click; libinput recognises taps.
            break;
        }
        if (ev->code > KEY_MAX || ev->value == 2) break;
        if (ev->value) {
            if (d->down[ev->code]) break;
            d->down[ev->code] = 1;
            if (held_elsewhere(d, ev->code)) break;
        } else {
            if (!d->down[ev->code]) break;
            d->down[ev->code] = 0;
            if (held_elsewhere(d, ev->code)) break;
        }
        if (ev->code == BTN_LEFT || ev->code == BTN_RIGHT ||
            ev->code == BTN_MIDDLE) {
            push_button(ev->code, ev->value);
        } else {
            push_key(ev->code, ev->value);
        }
        break;
    case EV_SYN:
        if (ev->code == SYN_REPORT) {
            if (d->abs_dirty) {
                push_abs_motion(d);
            }
            push_motion(d);
        }
        break;
    default:
        break;
    }
}

void x12_evdev_pump(const struct pollfd *pfds, int count) {
    for (int i = 0; i < count && i < n_devs; i++) {
        if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            continue;
        }
        uint8_t buf[4096];
        ssize_t n = -1;
        while ((n = read(devs[i].fd, buf, sizeof buf)) > 0) {
            // one read usually carries a whole report batch
            size_t per = sizeof(struct input_event);
            for (ssize_t off = 0; off + (ssize_t)per <= n;
                 off += (ssize_t)per) {
                struct input_event ev;
                memcpy(&ev, buf + off, per);
                feed(&devs[i], &ev);
            }
        }
        if ((pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) || n == 0 ||
            (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            release_device(&devs[i]);
            close(devs[i].fd);
            devs[i].fd = -1;
            devs[i].rel_x = devs[i].rel_y = 0;
            devs[i].abs_dirty = 0;
        }
    }
    int keep = 0;
    for (int i = 0; i < n_devs; ++i)
        if (devs[i].fd >= 0) devs[keep++] = devs[i];
    n_devs = keep;
}
