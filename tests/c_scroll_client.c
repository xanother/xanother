// scroll repro client: maps a window at a fixed spot and logs every
// button event it receives. stdin drives the "tab switch": the window
// under the stationary cursor is destroyed and a fresh one is mapped
// in its place, exactly what a browser does to the content window.
// usage: c_scroll_client <display> <logfile>

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <X11/Xlib.h>

static int logfd = -1;

static void logline(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (logfd >= 0)
        write(logfd, buf, (size_t)n);
}

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static Window make_win(Display *d, Window parent, int x, int y)
{
    XSetWindowAttributes a;
    a.background_pixel = WhitePixel(d, DefaultScreen(d));
    a.event_mask = ButtonPressMask | ButtonReleaseMask | ExposureMask |
        StructureNotifyMask | PointerMotionHintMask;
    Window w = XCreateWindow(d, parent, x, y, 200, 200, 0,
                             CopyFromParent, InputOutput, CopyFromParent,
                             CWBackPixel | CWEventMask, &a);
    XMapWindow(d, w);
    return w;
}

// a scroll is a self copy: the window blits its own content and paints
// the exposed strip. the band pattern gives the compositor distinct
// pixel evidence per step
static void paint(Display *d, Window w, unsigned long color)
{
    XGCValues gv;
    gv.foreground = color;
    GC gc = XCreateGC(d, w, GCForeground, &gv);
    XFillRectangle(d, w, gc, 0, 0, 200, 200);
    XFreeGC(d, gc);
}

static void scroll_step(Display *d, Window w, unsigned long exposed)
{
    XGCValues gv;
    GC gc = XCreateGC(d, w, 0, &gv);
    // shift the window content up by 40 px, like a scrolled page
    XCopyArea(d, w, w, gc, 0, 40, 200, 160, 0, 0);
    gv.foreground = exposed;
    XChangeGC(d, gc, GCForeground, &gv);
    XFillRectangle(d, w, gc, 0, 160, 200, 40);
    XFreeGC(d, gc);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <display> <logfile>\n", argv[0]);
        return 2;
    }
    Display *d = XOpenDisplay(argv[1]);
    if (!d) {
        fprintf(stderr, "no display %s\n", argv[1]);
        return 2;
    }
    logfd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    set_nonblock(0);

    Window root = DefaultRootWindow(d);
    Window w = make_win(d, root, 100, 100);
    XFlush(d);
    logline("ready\n");

    int alive = 1;
    while (alive) {
        // stdin commands, one line at a time
        char cmd[64];
        ssize_t n = read(0, cmd, sizeof(cmd) - 1);
        if (n > 0) {
            cmd[n] = 0;
            if (strstr(cmd, "switch")) {
                // the tab switch: kill the window the cursor sits on,
                // map a brand new one at the same place
                XDestroyWindow(d, w);
                XSync(d, False);
                w = make_win(d, root, 100, 100);
                XFlush(d);
                logline("switched\n");
            } else if (strstr(cmd, "warp")) {
                XWarpPointer(d, None, root, 0, 0, 0, 0, 20, 20);
                XSync(d, False);
                logline("warped\n");
            } else if (strstr(cmd, "unmap")) {
                XUnmapWindow(d, w);
                XSync(d, False);
                XMapWindow(d, w);
                XFlush(d);
                logline("remapped\n");
            } else if (strncmp(cmd, "paint ", 6) == 0) {
                unsigned long c = strtoul(cmd + 6, NULL, 16);
                paint(d, w, c);
                XFlush(d);
                logline("painted %06lx\n", c);
            } else if (strncmp(cmd, "scrollstep ", 11) == 0) {
                unsigned long c = strtoul(cmd + 11, NULL, 16);
                scroll_step(d, w, c);
                XFlush(d);
                logline("scrolled %06lx\n", c);
            } else if (strstr(cmd, "quit")) {
                alive = 0;
            }
        }

        while (alive && XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            switch (ev.type) {
            case ButtonPress:
                logline("press %d\n", (int)ev.xbutton.button);
                break;
            case ButtonRelease:
                logline("release %d\n", (int)ev.xbutton.button);
                break;
            case DestroyNotify:
                logline("destroyed 0x%lx\n", (unsigned long)ev.xdestroywindow.window);
                break;
            case MapNotify:
                logline("mapped 0x%lx\n", (unsigned long)ev.xmap.window);
                break;
            }
        }
        XFlush(d);
        usleep(20000);
    }
    XCloseDisplay(d);
    close(logfd);
    return 0;
}
