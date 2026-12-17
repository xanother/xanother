// SPDX-License-Identifier: MIT
// Inside an otherwise empty 800x480 X12 test session, compare a crop of
// the SERVER's PPM (not the client's pixmap) after each move and unmap.
#include <X11/Xlib.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int matches(const char *path, int wx, int wy) {
    static unsigned char rgb[480][800][3];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char head[sizeof "P6\n800 480\n255\n" - 1];
    int ok = fread(head,1,sizeof head,f) == sizeof head &&
             !memcmp(head,"P6\n800 480\n255\n",sizeof head) &&
             fread(rgb,1,sizeof rgb,f) == sizeof rgb;
    fclose(f);
    for (int y=32; ok && y<160; y++) for (int x=32; x<300; x++) {
        int inside = x>=wx && x<wx+80 && y>=wy && y<wy+46;
        if (memcmp(rgb[y][x], inside ? "\xff\x77\x11" : "\x11\x22\x33", 3)) return 0;
    }
    return ok;
}

int main(int argc, char **argv) {
    assert(argc==2);
    Display *d = XOpenDisplay(NULL);
    assert(d);
    Window parent = XCreateSimpleWindow(d,DefaultRootWindow(d),32,32,268,128,0,0,0x112233);
    Window win = XCreateSimpleWindow(d,parent,0,0,80,46,0,0,0xff7711);
    XMapWindow(d,parent);
    XMapWindow(d,win);
    for (int i=0; i<=20; i++) {
        int x = (i*39)%185, y = (i*13)%77;
        if (i<20) XMoveWindow(d,win,x,y); else XUnmapWindow(d,win);
        XSync(d,False);
        int tries=0;
        while (!matches(argv[1],i==20 ? -100 : x+32,y+32) && ++tries<200) usleep(10000);
        if (tries==200) { fprintf(stderr,"stale/missing pixels at step %d\n",i); return 1; }
    }
    XCloseDisplay(d);
    puts("Xx12 move/unmap pixels: PASS");
}
