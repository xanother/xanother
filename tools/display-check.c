// SPDX-License-Identifier: MIT
// One-shot startup probe. The parent enforces an independent timeout so
// a blocked X request cannot keep a failed login alive indefinitely.
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

static int wm_ready(Display *d, Window root) {
    Atom type, prop = XInternAtom(d, "_NET_SUPPORTING_WM_CHECK", False);
    unsigned long count, more;
    int bits;
    unsigned char *data = NULL;
    int ok = XGetWindowProperty(d, root, prop, 0, 1, False, XA_WINDOW, &type,
                 &bits, &count, &more, &data) == Success && type == XA_WINDOW &&
                 bits == 32 && count == 1 && data && *(Window *)data != None;
    if (data) XFree(data);
    return ok;
}
static long seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}
static void label(Display *d, Window w, GC gc, int x, int y, const char *text) {
    XDrawString(d, w, gc, x, y, text, (int)strlen(text));
}
int main(int argc, char **argv) {
    Display *d = XOpenDisplay(NULL);
    if (!d) return 2;
    Window root = DefaultRootWindow(d);
    long deadline = seconds() + 20;
    while (!wm_ready(d, root)) {
        if (seconds() >= deadline) {
            fprintf(stderr, "x12-display-check: Xfce window manager timeout\n");
            return 3;
        }
        usleep(200000);
    }
    fprintf(stderr, "x12-display-check: window manager ready\n");
    if (argc != 2 || strcmp(argv[1], "--confirm")) {
        XCloseDisplay(d);
        return 0;
    }
    XSetWindowAttributes a = {.override_redirect=True,.background_pixel=0x102039,
        .event_mask=ExposureMask|KeyPressMask|ButtonPressMask|StructureNotifyMask};
    Window w = XCreateWindow(d,root,45,68,470,166,0,CopyFromParent,InputOutput,
                            CopyFromParent,CWOverrideRedirect|CWBackPixel|CWEventMask,&a);
    GC gc = XCreateGC(d,w,0,NULL);
    XStoreName(d,w,"X12 Display Check");
    XMapRaised(d,w);
    Window tags[7];
    int ntags = 0;
    a.event_mask = ExposureMask;
    a.background_pixel = 0x4fe0be;
    const char *heads = getenv("X12_CHECK_HEADS");
    while (heads && *heads && ntags < 7) {
        unsigned x,y;
        if (sscanf(heads,"%4u,%4u",&x,&y) != 2 || x>=8192 || y>=8192) break;
        Window tag = XCreateWindow(d,root,x+45,y+68,340,86,0,CopyFromParent,
            InputOutput,CopyFromParent,CWOverrideRedirect|CWBackPixel|CWEventMask,&a);
        tags[ntags++] = tag;
        XMapRaised(d,tag);
        heads = strchr(heads,';');
        if (heads) heads++;
    }
    XFlush(d);
    deadline = seconds() + 30;
    int result = 4;
    long previous = -1;
    while (seconds() < deadline) {
        while (XPending(d)) {
            XEvent e;
            XNextEvent(d,&e);
            if (e.type == MapNotify) XSetInputFocus(d,w,RevertToPointerRoot,CurrentTime);
            if (e.type == Expose) previous = -1;
            if (e.type == KeyPress && !e.xkey.send_event) {
                KeySym key = XLookupKeysym(&e.xkey,0);
                if (key == XK_Escape) goto done;
                if (key == XK_Return || key == XK_KP_Enter) { result = 0; goto done; }
            }
            if (e.type == ButtonPress && !e.xbutton.send_event && e.xbutton.button == 1 &&
                e.xbutton.y >= 99 && e.xbutton.y < 141) {
                if (e.xbutton.x >= 24 && e.xbutton.x < 226) { result = 0; goto done; }
                if (e.xbutton.x >= 244 && e.xbutton.x < 446) goto done;
            }
        }
        long left = deadline - seconds();
        if (previous != left) {
            previous = left;
            char line[80];
            snprintf(line,sizeof line,"Return to login in %2ld s unless confirmed",left);
            XSetForeground(d,gc,0x102039);
            for (int i=0; i<ntags; i++) {
                char title[48];
                snprintf(title,sizeof title,"X12  /  OUTPUT %d",i+2);
                label(d,tags[i],gc,24,34,title);
                label(d,tags[i],gc,24,58,"Confirm on the primary display");
            }
            XFillRectangle(d,w,gc,0,0,470,166);
            XSetForeground(d,gc,0xffffff);
            label(d,w,gc,24,32,"X12  /  DISPLAY CHECK");
            label(d,w,gc,24,54,"Can you see your desktop?");
            label(d,w,gc,24,75,line);
            XSetForeground(d,gc,0x4fe0be);
            XFillRectangle(d,w,gc,24,99,202,42);
            XSetForeground(d,gc,0x102039);
            label(d,w,gc,69,124,"Keep  [Enter]");
            XSetForeground(d,gc,0xffffff);
            XDrawRectangle(d,w,gc,244,99,201,41);
            label(d,w,gc,298,124,"Exit  [Esc]");
            XFlush(d);
        }
        struct pollfd fd = {.fd=ConnectionNumber(d),.events=POLLIN};
        poll(&fd,1,200);
    }
done:
    fprintf(stderr,"x12-display-check: display %s\n", result ? "unconfirmed" : "confirmed");
    XCloseDisplay(d);
    return result;
}
