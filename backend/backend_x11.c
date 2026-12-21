// SPDX-License-Identifier: MIT
// Fixed-size nested host. The outer X server owns input and the cursor.
#include "backend.h"
#include "state.h"
#include "input.h"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Display *d;
static Window win;
static XImage *image;
static Atom protocols, close_msg;
static int quit;
static uint32_t width = 1280, height = 720;
static unsigned char keys[256], buttons[4];

static int init(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--width")) width = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--height")) height = atoi(argv[++i]);
    }
    if (!width || !height || width > 8192 || height > 8192) return -1;
    d = XOpenDisplay(NULL);
    if (!d) return -1;
    int s = DefaultScreen(d);
    Visual *v = DefaultVisual(d, s);
    image = XCreateImage(d, v, DefaultDepth(d,s), ZPixmap, 0, NULL,
                         width, height, 32, 0);
    if (!image || image->bits_per_pixel != 32 || image->red_mask != 0xff0000 ||
        image->green_mask != 0xff00 || image->blue_mask != 0xff ||
        image->byte_order != LSBFirst) {
        fprintf(stderr, "X12 window requires a 32-bit BGRX XImage\n");
        return -1;
    }
    image->data = calloc(height, image->bytes_per_line);
    if (!image->data) return -1;
    win = XCreateSimpleWindow(d, RootWindow(d,s), 0, 0, width, height, 0, 0, 0);
    XSizeHints hints = {.flags=PMinSize|PMaxSize, .min_width=width, .max_width=width,
                        .min_height=height, .max_height=height};
    XSetWMNormalHints(d, win, &hints);
    XStoreName(d, win, "X12 - nested desktop");
    protocols = XInternAtom(d, "WM_PROTOCOLS", False);
    close_msg = XInternAtom(d, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(d, win, &close_msg, 1);
    XSelectInput(d, win, ExposureMask|KeyPressMask|KeyReleaseMask|FocusChangeMask|
                 ButtonPressMask|ButtonReleaseMask|PointerMotionMask|StructureNotifyMask);
    XMapWindow(d, win);
    XFlush(d);
    return 0;
}

static void size(uint32_t *w, uint32_t *h) { *w = width; *h = height; }
static int count(void) { return 1; }
static int info(int i, struct x12_out_info *out) {
    if (i) return 0;
    *out = (struct x12_out_info){.name="X12-window", .live=1, .width=width,
                                  .height=height, .refresh_millihz=60000};
    return 1;
}
static void paint(int x, int y, int w, int h) {
    if (!quit) XPutImage(d, win, DefaultGC(d,DefaultScreen(d)), image, x,y,x,y,w,h);
}
static void present(const uint32_t *fb, const struct x12_rect *r, int n) {
    for (int i=0; i<n; i++) {
        int x = r[i].x < 0 ? 0 : r[i].x, y = r[i].y < 0 ? 0 : r[i].y;
        int64_t right = (int64_t)r[i].x + r[i].w, bottom = (int64_t)r[i].y + r[i].h;
        if (right > width) right = width;
        if (bottom > height) bottom = height;
        if (right <= x || bottom <= y) continue;
        for (int row=y; row<bottom; row++)
            memcpy(image->data + row * image->bytes_per_line + x*4,
                   fb + row*width + x, (right-x)*4);
        paint(x,y,right-x,bottom-y);
    }
    XFlush(d);
}
static void motion(int x, int y) {
    // X11's implicit grab delivers out-of-window coordinates during drags.
    // Keep the release on the nested desktop so the bridge sees button-up.
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= (int)width) x = (int)width - 1;
    if (y >= (int)height) y = (int)height - 1;
    x12_input_push(&(struct x12_input_event){.kind=IN_MOTION,.x=x,.y=y});
}
static void press(enum x12_input_kind kind, unsigned code, int down) {
    (kind == IN_KEY ? keys : buttons)[code] = down;
    x12_input_push(&(struct x12_input_event){.kind=kind,.code=code,.pressed=down});
}
static void pump(void) {
    while (!quit && XPending(d)) {
        XEvent e;
        XNextEvent(d, &e);
        switch (e.type) {
        case ClientMessage:
            if (e.xclient.message_type == protocols && (Atom)e.xclient.data.l[0] == close_msg)
                quit = 1;
            break;
        case DestroyNotify: quit = 1; break;
        case Expose: paint(0,0,width,height); break;
        case MotionNotify: motion(e.xmotion.x,e.xmotion.y); break;
        case ButtonPress: case ButtonRelease: {
            unsigned b = e.xbutton.button;
            motion(e.xbutton.x,e.xbutton.y);
            // X11 left/middle/right is 1/2/3. The router uses 1/3/2.
            if (b && b <= 3)
                press(IN_BUTTON, b == 1 ? 1 : 5-b, e.type == ButtonPress);
            else if (b >= 4 && b <= 7 && e.type == ButtonPress) {
                struct x12_input_event axis = {.kind=IN_AXIS,.value=b%2 ? 256 : -256};
                if (!x12_input_enum("axis_kind", b<6 ? "vertical-scroll" : "horizontal-scroll",
                                    &axis.axis)) x12_input_push(&axis);
            }
            break;
        }
        case KeyPress: case KeyRelease:
            if (e.xkey.keycode >= 8 && e.xkey.keycode <= 255)
                press(IN_KEY,e.xkey.keycode-8,e.type == KeyPress);
            break;
        case FocusOut:
            for (unsigned i=0; i<256; i++) if (keys[i]) press(IN_KEY,i,0);
            for (unsigned i=1; i<=3; i++) if (buttons[i]) press(IN_BUTTON,i,0);
            break;
        }
    }
}
static int event_fd(void) { return ConnectionNumber(d); }
static int halt(void) { return quit; }
static void finish(void) { XDestroyImage(image); XCloseDisplay(d); }
const struct x12_backend_ops x12_backend_x11 = {
    .init=init,.get_size=size,.present=present,.output_count=count,.output_info=info,
    .event_fd=event_fd,.pump=pump,.halt_requested=halt,.shutdown=finish,.host_cursor=1
};
