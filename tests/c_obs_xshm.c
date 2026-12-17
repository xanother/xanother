// SPDX-License-Identifier: MIT
// Disposable mixed-pair X12 only. Run once per monitor using capture.auth.
#include <obs.h>
#include <obs-nix-platform.h>
#include <X11/Xlib.h>
#include <assert.h>
#include <unistd.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
static atomic_int seen;
static void check(void *param,struct video_data *f) {
    (void)param;
    const unsigned char *p=f->data[0]+16*f->linesize[0]+16*4;
    if (p[2]>200 && p[1]<40) atomic_fetch_or(&seen,1);
    if (p[1]>200 && p[2]<40) atomic_fetch_or(&seen,2);
}
int main(int argc,char **argv) {
    assert(argc==3);
    int h=atoi(argv[1]);
    XInitThreads();
    Display *d=XOpenDisplay(NULL);
    assert(d);
    XSetWindowAttributes a={.override_redirect=True,.background_pixel=0xff0000};
    Window w=XCreateWindow(d,DefaultRootWindow(d),h?3440:0,0,180,180,0,CopyFromParent,
        InputOutput,CopyFromParent,CWOverrideRedirect|CWBackPixel,&a);
    XMapRaised(d,w);
    XSync(d,False);
    obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
    obs_set_nix_platform_display(d);
    assert(obs_startup("en-US",NULL,NULL));
    if(getenv("OBS_DATA")) obs_add_data_path(getenv("OBS_DATA"));
    struct obs_video_info vi={.graphics_module="libobs-opengl.so.1",
        .fps_num=10,.fps_den=1,.base_width=160,.base_height=160,
        .output_width=160,.output_height=160,.output_format=VIDEO_FORMAT_BGRA,
        .colorspace=VIDEO_CS_709,.range=VIDEO_RANGE_FULL,.scale_type=OBS_SCALE_BILINEAR};
    assert(obs_reset_video(&vi)==0);
    obs_module_t *m=NULL;
    assert(obs_open_module(&m,getenv("OBS_CAPTURE"),getenv("OBS_LOCALE"))==0);
    assert(obs_init_module(m));
    obs_data_t *collection=obs_data_create_from_json_file(argv[2]);
    assert(collection);
    obs_data_array_t *sources=obs_data_get_array(collection,"sources");
    assert(sources && obs_data_array_count(sources)>=4);
    obs_data_t *cfg=obs_data_array_item(sources,2*h);
    obs_source_t *s=obs_load_source(cfg);
    obs_data_array_release(sources);
    obs_data_release(collection);
    assert(s);
    obs_set_output_source(0,s);
    obs_add_raw_video_callback(NULL,check,NULL);
    for(int i=0;i<50 && !(atomic_load(&seen)&1);i++) usleep(100000);
    XSetWindowBackground(d,w,0x00ff00);
    XClearWindow(d,w);
    XSync(d,False);
    for(int i=0;i<50 && !(atomic_load(&seen)&2);i++) usleep(100000);
    fprintf(stderr,"OBS head=%d %ux%u colors=%d\n",h,obs_source_get_width(s),obs_source_get_height(s),atomic_load(&seen));
    obs_remove_raw_video_callback(check,NULL);
    obs_set_output_source(0,NULL);
    obs_source_release(s);
    obs_data_release(cfg);
    obs_shutdown();
    XCloseDisplay(d);
    return atomic_load(&seen)!=3;
}
