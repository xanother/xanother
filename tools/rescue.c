// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>

static Display *d;
static Window root;
static Atom atom(const char *s) { return XInternAtom(d,s,False); }
static Window active(void) {
    Atom type;
    int bits;
    unsigned long count, rest;
    unsigned char *data = NULL;
    Window w = None;
    if (XGetWindowProperty(d,root,atom("_NET_ACTIVE_WINDOW"),0,1,False,
        XA_WINDOW,&type,&bits,&count,&rest,&data)==Success &&
        type==XA_WINDOW && bits==32 && count==1 && data) w=*(Window *)data;
    if (data) XFree(data);
    return w;
}
static void request(Window w,const char *name,long a,long b,long c,long e,long f) {
    XEvent msg = {0};
    msg.xclient.type=ClientMessage;
    msg.xclient.display=d;
    msg.xclient.window=w;
    msg.xclient.message_type=atom(name);
    msg.xclient.format=32;
    long *v=msg.xclient.data.l;
    v[0]=a; v[1]=b; v[2]=c; v[3]=e; v[4]=f;
    XSendEvent(d,root,False,SubstructureRedirectMask|SubstructureNotifyMask,&msg);
}

static int gone(Display *display, XErrorEvent *event) {
    (void)display;
    (void)event;
    return 0;
}
static Window find_app(const char *name) {
    Atom type;
    int bits;
    unsigned long count,rest;
    unsigned char *data=NULL;
    Window found=None;
    XErrorHandler old=XSetErrorHandler(gone);
    if (XGetWindowProperty(d,root,atom("_NET_CLIENT_LIST_STACKING"),0,4096,False,
        XA_WINDOW,&type,&bits,&count,&rest,&data)==Success &&
        type==XA_WINDOW && bits==32 && data) {
        while (count && !found) {
            Window w=((Window *)data)[--count];
            XClassHint hint={0};
            if (XGetClassHint(d,w,&hint)) {
                if ((hint.res_name && strcasestr(hint.res_name,name)) ||
                    (hint.res_class && strcasestr(hint.res_class,name))) found=w;
                if (hint.res_name) XFree(hint.res_name);
                if (hint.res_class) XFree(hint.res_class);
            }
        }
    }
    if (data) XFree(data);
    XSync(d,False);
    XSetErrorHandler(old);
    return found;
}

int main(int argc,char **argv) {
    d=XOpenDisplay(NULL);
    if (!d) return 2;
    root=DefaultRootWindow(d);
    Window before=active(), w=None;
    if (argc==2 && !strcmp(argv[1],"--current")) w=before;
    else if (argc==2 && (!strcmp(argv[1],"--telegram") || !strcmp(argv[1],"--vesktop"))) {
        w=find_app(argv[1]+2);
        if (!w) {
            fprintf(stderr,"No managed application window found.\n");
            XCloseDisplay(d);
            return 1;
        }
        Atom type;
        int bits;
        unsigned long count,rest;
        unsigned char *data=NULL;
        if (XGetWindowProperty(d,root,atom("_NET_CURRENT_DESKTOP"),0,1,False,
            XA_CARDINAL,&type,&bits,&count,&rest,&data)==Success &&
            type==XA_CARDINAL && bits==32 && count && data)
            request(w,"_NET_WM_DESKTOP",*(long *)data,2,0,0,0);
        if (data) XFree(data);
        request(w,"_NET_WM_STATE",0,atom("_NET_WM_STATE_SHADED"),0,2,0);
    }
    else {
        puts("Выбери нужное окно на панели Xfce или через Alt+Tab в течение 15 секунд.");
        fflush(stdout);
        for (int i=0; i<150; i++) {
            usleep(100000);
            Window candidate=active();
            if (candidate && candidate!=before) {
                usleep(250000);
                if (active()==candidate) { w=candidate; break; }
            }
        }
    }
    if (!w || w==root) {
        fprintf(stderr,"Xfce не передал активное окно. Повтори через Alt+Tab.\n");
        return 1;
    }
    request(w,"_NET_WM_STATE",0,atom("_NET_WM_STATE_FULLSCREEN"),0,2,0);
    request(w,"_NET_WM_STATE",0,atom("_NET_WM_STATE_MAXIMIZED_VERT"),
            atom("_NET_WM_STATE_MAXIMIZED_HORZ"),2,0);
    request(w,"_NET_MOVERESIZE_WINDOW",NorthWestGravity|(15<<8)|(2<<12),64,80,800,550);
    request(w,"_NET_ACTIVE_WINDOW",2,CurrentTime,0,0,0);
    XSync(d,False);
    printf("Запрошен перенос окна 0x%lx на первый монитор.\n",w);
    XCloseDisplay(d);
    return 0;
}
