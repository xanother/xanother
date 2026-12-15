// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT

// Xorg input devices fed by the X12 seat.

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <X11/X.h>
#include "mi.h"
#include <X11/Xproto.h>
#include "scrnintstr.h"
#include "inputstr.h"
#include "mipointer.h"
#include "xkbsrv.h"
#include "xserver-properties.h"
#include "exevents.h"
#include "extinit.h"
#include "inpututils.h"

#include "x12-client.h"

#include "x12_protocol.h"

enum {
    X12_SCROLL_VERTICAL = 2,
    X12_SCROLL_HORIZONTAL,
    X12_NAXES
};
#define X12_NBUTTONS 7
#define X12_SCROLL_UNIT 256
// DIX reserves four internal events per emulated legacy wheel step.
#define X12_SCROLL_CHUNK (16 * X12_SCROLL_UNIT)
#define X12_SCROLL_LIMIT (256 * X12_SCROLL_UNIT)

static DeviceIntPtr x12_pointer_dev;
static DeviceIntPtr x12_keyboard_dev;
static Bool x12_input_debug;
static Bool x12_pointer_position_known;
static int x12_pointer_x, x12_pointer_y;

static void
x12_input_position(int flags)
{
    ValuatorMask mask;
    valuator_mask_zero(&mask);
    valuator_mask_set(&mask, 0, x12_pointer_x);
    valuator_mask_set(&mask, 1, x12_pointer_y);
    QueuePointerEvents(x12_pointer_dev, MotionNotify, 0,
                       POINTER_ABSOLUTE | POINTER_SCREEN | flags, &mask);
}

void
x12_bridge_input_enter(int32_t x, int32_t y)
{
    if (!x12_pointer_dev) return;
    x12_pointer_x = x;
    x12_pointer_y = y;
    x12_pointer_position_known = TRUE;
    x12_input_position(POINTER_NORAW);
}

void
x12_bridge_input_relative_motion(int32_t x, int32_t y, double dx, double dy)
{
    if (!x12_pointer_dev) return;
    if (dx || dy) {
        // Keep XI2 raw deltas separate from absolute desktop position.
        ValuatorMask mask;
        valuator_mask_zero(&mask);
        valuator_mask_set_double(&mask, 0, dx);
        valuator_mask_set_double(&mask, 1, dy);
        QueuePointerEvents(x12_pointer_dev, MotionNotify, 0,
                           POINTER_RELATIVE | POINTER_RAWONLY, &mask);
    }
    x12_bridge_input_enter(x, y);
}

void
x12_bridge_input_motion(int32_t x, int32_t y)
{
    if (x12_pointer_position_known)
        x12_bridge_input_relative_motion(x, y, (double)x - x12_pointer_x, (double)y - x12_pointer_y);
    else
        x12_bridge_input_enter(x, y);
}

static void
x12_sync_pointer_position(void)
{
    if (!x12_pointer_position_known) return;

    int x, y;
    miPointerGetPosition(x12_pointer_dev, &x, &y);
    // An X11 warp moves the DIX sprite, while the visible KMS cursor still
    // follows the X12 seat. Use the seat position for the next physical event.
    if (x != x12_pointer_x || y != x12_pointer_y)
        x12_input_position(POINTER_NORAW);
}

void
x12_bridge_input_button(uint32_t button, int pressed)
{
    if (!x12_pointer_dev) {
        return;
    }
    // the x12 numbering is 1 left, 2 right, 3 middle, dix wants the
    // classic 2 middle, 3 right
    int index = button == 2 ? 3 : button == 3 ? 2 : (int)button;
    x12_sync_pointer_position();
    ValuatorMask mask;
    valuator_mask_zero(&mask);
    QueuePointerEvents(x12_pointer_dev,
                       pressed ? ButtonPress : ButtonRelease, index, 0,
                       &mask);
}

void
x12_bridge_input_axis(int32_t kind, int32_t value)
{
    if (!x12_pointer_dev || !value) return;

    int axis;
    switch (kind) {
    case X12_POINTER_AXIS_KIND_VERTICAL_SCROLL:
        axis = X12_SCROLL_VERTICAL;
        break;
    case X12_POINTER_AXIS_KIND_HORIZONTAL_SCROLL:
        axis = X12_SCROLL_HORIZONTAL;
        break;
    default:
        return;
    }
    if (x12_input_debug)
        ErrorF("X12 input: axis %d value %d\n", kind, value);

    x12_sync_pointer_position();

    // Keep an oversized sample on its original target. Splitting it gives
    // DIX room to emit paired legacy wheel events alongside XI2 motion.
    if (value > X12_SCROLL_LIMIT) value = X12_SCROLL_LIMIT;
    if (value < -X12_SCROLL_LIMIT) value = -X12_SCROLL_LIMIT;
    while (value) {
        int32_t step = value;
        if (step > X12_SCROLL_CHUNK) step = X12_SCROLL_CHUNK;
        if (step < -X12_SCROLL_CHUNK) step = -X12_SCROLL_CHUNK;
        ValuatorMask mask;
        valuator_mask_zero(&mask);
        valuator_mask_set_double(&mask, axis, (double)step / X12_SCROLL_UNIT);
        QueuePointerEvents(x12_pointer_dev, MotionNotify, 0,
                           POINTER_RELATIVE, &mask);
        value -= step;
    }
}

void
x12_bridge_input_key(uint32_t code, int pressed)
{
    if (!x12_keyboard_dev) {
        return;
    }
    // evdev code to dix keycode, the xfree86 convention shift
    QueueKeyboardEvents(x12_keyboard_dev,
                        pressed ? KeyPress : KeyRelease, (int)code + 8);
}

void
ProcessInputEvents(void)
{
    mieqProcessInputEvents();
}

void
DDXRingBell(int volume, int pitch, int duration)
{
    (void)volume;
    (void)pitch;
    (void)duration;
}

static int
x12KeybdProc(DeviceIntPtr pDevice, int onoff)
{
    DevicePtr pDev = (DevicePtr)pDevice;

    switch (onoff) {
    case DEVICE_INIT:
        InitKeyboardDeviceStruct(pDevice, NULL, NULL, NULL);
        break;
    case DEVICE_ON:
        pDev->on = TRUE;
        break;
    case DEVICE_OFF:
        pDev->on = FALSE;
        break;
    case DEVICE_CLOSE:
        break;
    }
    return Success;
}

static int
x12MouseProc(DeviceIntPtr pDevice, int onoff)
{
    BYTE map[X12_NBUTTONS + 1];
    DevicePtr pDev = (DevicePtr)pDevice;
    Atom btn_labels[X12_NBUTTONS] = { 0 };
    Atom axes_labels[X12_NAXES] = { 0 };

    switch (onoff) {
    case DEVICE_INIT:
        for (int i = 1; i <= X12_NBUTTONS; ++i) {
            map[i] = i;
        }
        btn_labels[0] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_LEFT);
        btn_labels[1] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_MIDDLE);
        btn_labels[2] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_RIGHT);
        axes_labels[0] = XIGetKnownProperty(AXIS_LABEL_PROP_REL_X);
        axes_labels[1] = XIGetKnownProperty(AXIS_LABEL_PROP_REL_Y);

        btn_labels[3] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_WHEEL_UP);
        btn_labels[4] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_WHEEL_DOWN);
        btn_labels[5] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_HWHEEL_LEFT);
        btn_labels[6] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_HWHEEL_RIGHT);
        axes_labels[X12_SCROLL_VERTICAL] = XIGetKnownProperty(AXIS_LABEL_PROP_REL_WHEEL);
        axes_labels[X12_SCROLL_HORIZONTAL] = XIGetKnownProperty(AXIS_LABEL_PROP_REL_HWHEEL);

        if (!InitPointerDeviceStruct(pDev, map, X12_NBUTTONS, btn_labels,
                                     (PtrCtrlProcPtr)NoopDDA,
                                     GetMotionHistorySize(), X12_NAXES,
                                     axes_labels) ||
            !SetScrollValuator(pDevice, X12_SCROLL_VERTICAL, SCROLL_TYPE_VERTICAL,
                               1.0, SCROLL_FLAG_PREFERRED) ||
            !SetScrollValuator(pDevice, X12_SCROLL_HORIZONTAL, SCROLL_TYPE_HORIZONTAL,
                               1.0, SCROLL_FLAG_PREFERRED))
            return BadAlloc;
        break;
    case DEVICE_ON:
        pDev->on = TRUE;
        break;
    case DEVICE_OFF:
        pDev->on = FALSE;
        break;
    case DEVICE_CLOSE:
        break;
    }
    return Success;
}

void
InitInput(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    DeviceIntPtr p, k;
    Atom xiclass;
    const char *debug = getenv("X12_BRIDGE_INPUT_DEBUG");
    x12_input_debug = debug && !strcmp(debug, "1");

    p = AddInputDevice(serverClient, x12MouseProc, TRUE);
    k = AddInputDevice(serverClient, x12KeybdProc, TRUE);
    x12_pointer_dev = p;
    x12_keyboard_dev = k;
    xiclass = MakeAtom(XI_MOUSE, sizeof(XI_MOUSE) - 1, TRUE);
    AssignTypeAndName(p, xiclass, "X12 pointer");
    xiclass = MakeAtom(XI_KEYBOARD, sizeof(XI_KEYBOARD) - 1, TRUE);
    AssignTypeAndName(k, xiclass, "X12 keyboard");
    (void)mieqInit();
}

void
CloseInput(void)
{
    mieqFini();
    x12_pointer_position_known = FALSE;
    x12_pointer_dev = NULL;
    x12_keyboard_dev = NULL;
}
