// SPDX-License-Identifier: MIT
// Test the renderer with real GLES draws and simulated linear BO imports.
// No DRM device, hardware allocation or page flip is exercised here.
#include <assert.h>
#include "../src/render/gpu.c"

_Static_assert(GBM_FORMAT_XRGB8888 == 0x34325258u, "XR24");
_Static_assert(GBM_FORMAT_ARGB8888 == 0x34325241u, "AR24");
_Static_assert(GBM_FORMAT_ABGR8888 == 0x34324241u, "AB24");

static uint32_t wanted, allocated;
static int native_attempts, allow_native, linear;
static int planes(struct gbm_bo *b) { assert(b); return 1; }
static uint32_t offset(struct gbm_bo *b, int i) { assert(b && !i); return 0; }
static uint64_t layout(struct gbm_bo *b) {
    assert(b);
    return linear ? 0 : 0x0300000000606013ULL;
}
static int accepts(uint32_t fmt, uint64_t mod) {
    assert(fmt == wanted && mod == 0x0300000000606013ULL);
    return allow_native;
}
static int live, reject_second, exported;
static uint32_t image_w, image_h;
static struct gbm_bo *create_bo(struct gbm_device *dev, uint32_t w, uint32_t h,
                                uint32_t fmt, uint32_t flags) {
    assert(dev == gbm_dev && w <= canvas_w && h <= canvas_h);
    image_w=w;
    image_h=h;
    assert(flags & GBM_BO_USE_SCANOUT);
    linear = !!(flags & GBM_BO_USE_LINEAR);
    if (!linear) native_attempts++;
    assert(flags & GBM_BO_USE_RENDERING);
    if (fmt != wanted || (reject_second && live)) {
        return NULL;
    }
    ++live;
    allocated = fmt;
    return calloc(1, 1);
}
static void destroy_bo(struct gbm_bo *b) { --live; free(b); }
static uint32_t bo_format(struct gbm_bo *b) { assert(b); return allocated; }
static uint32_t bo_stride(struct gbm_bo *b) { assert(b); return 4 * image_w; }
static int export_bo(struct gbm_bo *b) {
    assert(b);
    exported = open("/dev/null", O_RDONLY | O_CLOEXEC);
    return exported;
}
static const char *extensions(EGLDisplay d, EGLint key) {
    assert(d == dpy && key == EGL_EXTENSIONS);
    return "EGL_EXT_image_dma_buf_import EGL_EXT_image_dma_buf_import_modifiers";
}
static EGLImageKHR make_image(EGLDisplay d, EGLContext c, EGLenum type,
                              EGLClientBuffer buf, const EGLint *attrs) {
    assert(d == dpy && !c && type == EGL_LINUX_DMA_BUF_EXT && !buf);
    assert(attrs[4] == EGL_LINUX_DRM_FOURCC_EXT && (uint32_t)attrs[5] == wanted);
    assert(attrs[7] == exported && attrs[11] == (int)image_w * 4);
    return (EGLImageKHR)&live;
}
static EGLBoolean destroy_image(EGLDisplay d, EGLImageKHR image) {
    assert(d == dpy && image == (EGLImageKHR)&live);
    return EGL_TRUE;
}
static void image_texture(GLenum target, void *image) {
    assert(target == GL_TEXTURE_2D && image == &live);
    p_glTexImage2D(target, 0, GL_RGBA8, image_w, image_h, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, NULL);
}

int main(void) {
    if (!x12_gpu_init(NULL)) {
        puts("GPU surfaces: SKIP (no GLES)");
        return 77;
    }
    assert(!gbm_dev);
    gbm_dev = (struct gbm_device *)&live;
    p_gbm_bo_create = create_bo;
    p_gbm_bo_destroy = destroy_bo;
    p_gbm_bo_get_format = bo_format;
    p_gbm_bo_get_stride = bo_stride;
    p_gbm_bo_get_fd = export_bo;
    p_eglQueryString = extensions;
    p_eglCreateImageKHR = make_image;
    p_eglDestroyImage = destroy_image;
    p_glEGLImageTargetTexture2DOES = image_texture;
    uint32_t formats[] = { GBM_FORMAT_XRGB8888, GBM_FORMAT_ARGB8888,
                           GBM_FORMAT_ABGR8888 };
    for (int i = 0; i < 3; ++i) {
        wanted = formats[i];
        uint32_t w = 3 + i, h = 2 + i;
        int fds[2];
        uint32_t strides[2];
        assert(x12_gpu_canvas(w, h));
        reject_second = 1;
        assert(!x12_gpu_present_setup(w, h, fds, strides));
        assert(!live && fds[0] == -1 && fds[1] == -1);
        assert(fcntl(exported, F_GETFD) == -1);
        reject_second = 0;
        assert(x12_gpu_present_setup(w, h, fds, strides));
        assert(live == 2 && fds[0] != fds[1]);
        uint32_t pixels[20], result[20];
        for (unsigned j = 0; j < w*h; ++j) {
            pixels[j] = 0xff102080u + j * 0x00030201u;
        }
        struct x12_rect full = {0, 0, w, h};
        struct x12_view view = {0, 0, w, h};
        struct x12_bufref ref = {0, w, h, 4*w, X12_FORMAT_XRGB8888,
                                 (uint8_t *)pixels, -1, 0};
        x12_gpu_fill(&full, 1);
        assert(x12_gpu_blend(&view, &ref, 256, &full, 1));
        for (int b = 0; b < 2; ++b) {
            assert(x12_gpu_present_format(b) == wanted);
            assert(x12_gpu_present_copy(b));
            assert(x12_gpu_present_readback(b, (uint8_t *)result, 4*w));
            assert(memcmp(result, pixels, 4*w*h) == 0);
            close(fds[b]);
        }
        x12_gpu_present_shutdown();
        assert(!live && !x12_gpu_present_format(0));
    }
    p_gbm_bo_get_plane_count = planes;
    p_gbm_bo_get_offset = offset;
    p_gbm_bo_get_modifier = layout;
    for (allow_native = 0; allow_native <= 1; allow_native++) {
        int fds[2];
        uint32_t strides[2];
        native_attempts = 0;
        assert(x12_gpu_setup_checked(canvas_w, canvas_h, fds, strides, accepts));
        assert(native_attempts && live == 2 && linear == !allow_native);
        for (int i = 0; i < 2; i++) {
            assert(x12_gpu_present_modifier(i) == layout(pres[i].bo));
            close(fds[i]);
        }
        x12_gpu_present_shutdown();
        assert(!live);
    }
    puts("GBM modifiers: PASS (simulated NVIDIA modifier and linear fallback)");
    // Exercise the real GPU crop and row order on an asymmetric desktop.
    wanted=GBM_FORMAT_XRGB8888;
    allow_native=1;
    const unsigned w=5360, h=1440;
    assert(x12_gpu_canvas(w,h));
    struct x12_rect tiles[X12_GPU_HEADS]={{0,0,3440,1440},{3440,0,1920,1080}};
    reject_second=1;
    assert(!x12_gpu_setup_heads(tiles,accepts) && !live);
    reject_second=0;
    assert(x12_gpu_setup_heads(tiles,accepts) && live==4);
    uint32_t *pixels=malloc((size_t)w*h*4);
    assert(pixels);
    struct x12_rect all={0,0,w,h};
    struct x12_view view={0,0,w,h};
    struct x12_bufref ref={0,w,h,w*4,X12_FORMAT_XRGB8888,(uint8_t*)pixels,-1,0};
    for (int b=0;b<2;b++) {
        for (unsigned y=0;y<h;y++) for (unsigned x=0;x<w;x++)
            pixels[y*w+x]=0xff000000u | ((x+13*b)&255u)<<16 | (y&255u)<<8 | ((x>=3440)?71:211);
        x12_gpu_fill(&all,1);
        assert(x12_gpu_blend(&view,&ref,256,&all,1));
        int slots[X12_GPU_HEADS] = {b, 1-b};
        struct x12_gpu_frame drawn[X12_GPU_HEADS];
        assert(x12_gpu_copy_fenced_heads(slots, drawn, NULL));
        for (int i=0;i<2;i++) {
            const struct x12_gpu_frame *t=&drawn[i];
            assert(t->slot == slots[i]);
            assert(t->dmabuf_fd == x12_gpu_heads(slots[i])[i].dmabuf_fd);
            assert(t->width==tiles[i].w && t->height==tiles[i].h);
            p_glBindFramebuffer(GL_FRAMEBUFFER,copy_fbo);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,
                                     pres[2*i+t->slot].tex,0);
            uint8_t *out=malloc((size_t)t->width*t->height*4);
            assert(out);
            p_glReadPixels(0,0,t->width,t->height,GL_RGBA,GL_UNSIGNED_BYTE,out);
            for (unsigned y=0;y<t->height;y++) for (unsigned x=0;x<t->width;x++) {
                uint32_t v=pixels[y*w+x+tiles[i].x];
                uint8_t *q=out+4*(y*t->width+x);
                assert(q[0]==((v>>16)&255) && q[1]==((v>>8)&255) && q[2]==(v&255) && q[3]==255);
            }
            free(out);
        }
    }
    free(pixels);
    x12_gpu_present_shutdown();
    assert(!live && !x12_gpu_heads(0));
    puts("split scanout: PASS 3440x1440 + 1920x1080, both slots, every pixel");
    gbm_dev = NULL;
    x12_gpu_shutdown();
    puts("GPU surfaces: PASS (real GL, simulated GBM, 3 formats, resize and rollback)");
    return 0;
}
