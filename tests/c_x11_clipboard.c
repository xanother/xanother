// SPDX-License-Identifier: MIT
// Use with a GTK text owner in a disposable X12 session.
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
    alarm(6);
    Display *d=XOpenDisplay(NULL);
    assert(d);
    Window w=XCreateSimpleWindow(d,DefaultRootWindow(d),0,0,1,1,0,0,0);
    Atom sel=XInternAtom(d,"CLIPBOARD",False);
    Atom utf=XInternAtom(d,"UTF8_STRING",False);
    Atom targets=XInternAtom(d,"TARGETS",False);
    assert(XGetSelectionOwner(d,sel)!=None);
    XConvertSelection(d,sel,targets,targets,w,CurrentTime);
    XConvertSelection(d,sel,utf,utf,w,CurrentTime);
    XFlush(d);
    int seen=0;
    for(int i=0;i<2;i++) {
        XEvent e;
        do { XNextEvent(d,&e); } while (e.type!=SelectionNotify);
        Atom prop=e.xselection.property;
        assert(prop==utf || prop==targets);
        Atom type;
        int fmt;
        unsigned char *data=NULL;
        unsigned long n,rest;
        assert(XGetWindowProperty(d,w,prop,0,4096,True,AnyPropertyType,
            &type,&fmt,&n,&rest,&data)==Success && data && n>0);
        if(prop==utf) {
            assert(fmt==8 && !strcmp((char *)data,"X12 текст αβγ"));
            seen|=1;
        } else {
            assert(fmt==32 && type==XA_ATOM);
            seen|=2;
        }
        XFree(data);
    }
    assert(seen==3);
    XCloseDisplay(d);
    puts("Concurrent clipboard PASS");
}
