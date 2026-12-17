// SPDX-License-Identifier: MIT
// Run in a disposable two-head desktop. Never store captured pixels.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int error;
static int denied(Display *d,XErrorEvent *e) {
    (void)d;
    error=e->error_code;
    return 0;
}
int main(int argc,char **argv) {
    assert(argc==3);
    int allow=!strcmp(argv[1],"allow");
    Display *d=XOpenDisplay(NULL);
    assert(d && XShmQueryExtension(d));
    XSetErrorHandler(denied);
    int s=DefaultScreen(d);
    Window root=DefaultRootWindow(d);
    XSelectInput(d, root, PropertyChangeMask | KeyPressMask | SubstructureNotifyMask);
    XWindowAttributes attrs;
    assert(XGetWindowAttributes(d, root, &attrs));
    assert(!error && attrs.your_event_mask == PropertyChangeMask);

    XShmSegmentInfo info={0};
    XImage *img=XShmCreateImage(d,DefaultVisual(d,s),DefaultDepth(d,s),
        ZPixmap,NULL,&info,64,64);
    assert(img);
    info.shmid=shmget(IPC_PRIVATE,img->bytes_per_line*64,IPC_CREAT|0600);
    assert(info.shmid>=0);
    img->data=info.shmaddr=shmat(info.shmid,NULL,0);
    assert(info.shmaddr!=(char *)-1);
    assert(XShmAttach(d,&info));
    XSync(d,False);
    shmctl(info.shmid,IPC_RMID,NULL);
    assert(!error);
    for (int h=0;h<2;h++) {
        int x=150+(h?atoi(argv[2]):0);
        unsigned long color=h?0x00ff00:0xff0000;
        XSetWindowAttributes a={.override_redirect=True,.background_pixel=color};
        Window w=XCreateWindow(d,root,x,150,64,64,0,CopyFromParent,InputOutput,
                               CopyFromParent,CWOverrideRedirect|CWBackPixel,&a);
        XMapRaised(d,w);
        XSync(d,False);
        assert(!error);
        int ok=XShmGetImage(d,root,img,x,150,AllPlanes);
        XSync(d,False);
        fprintf(stderr,"XSHM head %d ok=%d error=%d\n",h,ok,error);
        if (allow) {
            assert(ok && !error && (XGetPixel(img,32,32)&0xffffff)==color);
            // the capture viewer cursor answer: the window relative
            // coordinates of a root query are the root coordinates,
            // zero here would pin the obs cursor image to the corner
            Window rw, rc;
            int rx, ry, wx, wy; unsigned mask;
            assert(XQueryPointer(d,root,&rw,&rc,&rx,&ry,&wx,&wy,&mask));
            assert(wx==rx && wy==ry);
        }
        else assert(!ok && (!error || error==BadAccess));
        error=0;
        XDestroyWindow(d,w);
    }
    XShmDetach(d,&info);
    XDestroyImage(img);
    shmdt(info.shmaddr);
    XCloseDisplay(d);
    puts("XSHM PASS");
}
