// SPDX-License-Identifier: MIT
// Real GLES shader, stub EGL image transport and fence export.
#include <assert.h>
#include "../src/render/gpu.c"
#include "cpu.h"

static int client_fd;
static uint64_t modifier;
static int imported, destroyed, flushed, sync_alive, extensions_on;
static uint8_t rgba[24];

static const char *extensions(EGLDisplay d, EGLint key) {
    assert(d == dpy && key == EGL_EXTENSIONS);
    return extensions_on ?
        "EGL_EXT_image_dma_buf_import EGL_EXT_image_dma_buf_import_modifiers EGL_ANDROID_native_fence_sync" :
        "EGL_EXT_image_dma_buf_import";
}

static EGLImageKHR make_image(EGLDisplay d, EGLContext c, EGLenum type,
                              EGLClientBuffer buf, const EGLint *a) {
    assert(d == dpy && !c && type == EGL_LINUX_DMA_BUF_EXT && !buf);
    assert(a[1] == 3 && a[3] == 2 && a[7] == client_fd && a[9] == 0 && a[11] == 12);
    if (extensions_on && modifier != IMPLICIT_MOD) {
        assert(a[12] == EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT);
        assert(a[14] == EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT);
        assert((uint32_t)a[13] == (uint32_t)modifier && (uint32_t)a[15] == modifier >> 32);
        assert(a[16] == EGL_NONE);
    } else assert(a[12] == EGL_NONE);
    imported++;
    return (EGLImageKHR)rgba;
}
static EGLBoolean destroy_image(EGLDisplay d, EGLImageKHR image) {
    assert(d == dpy && image == (EGLImageKHR)rgba);
    destroyed++;
    return EGL_TRUE;
}
static void image_texture(GLenum target, void *image) {
    assert(target == GL_TEXTURE_2D && image == rgba);
    p_glTexImage2D(target, 0, GL_RGBA8, 3, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}
static EGLSyncKHR sync_create(EGLDisplay d, EGLenum type, const EGLint *attrs) {
    assert(d == dpy && type == EGL_SYNC_NATIVE_FENCE_ANDROID && !attrs);
    sync_alive++;
    return (EGLSyncKHR)rgba;
}
static EGLBoolean sync_destroy(EGLDisplay d, EGLSyncKHR sync) {
    assert(d == dpy && sync == (EGLSyncKHR)rgba);
    sync_alive--;
    return EGL_TRUE;
}
static int sync_dup(EGLDisplay d, EGLSyncKHR sync) {
    assert(d == dpy && sync == (EGLSyncKHR)rgba && flushed && sync_alive);
    return open("/dev/null", O_RDONLY | O_CLOEXEC);
}
static void flush_test(void) { flushed++; }
static __eglMustCastToProperFunctionPointerType proc(const char *n) {
    if (!strcmp(n,"eglCreateSyncKHR")) return (__eglMustCastToProperFunctionPointerType)sync_create;
    if (!strcmp(n,"eglDestroySyncKHR")) return (__eglMustCastToProperFunctionPointerType)sync_destroy;
    if (!strcmp(n,"eglDupNativeFenceFDANDROID")) return (__eglMustCastToProperFunctionPointerType)sync_dup;
    return NULL;
}
int main(void) {
    if (!x12_gpu_init(NULL)) { puts("GLES DMA-BUF import: SKIP"); return 77; }
    assert(x12_gpu_canvas(3, 2));
    p_eglQueryString = extensions;
    p_eglCreateImageKHR = make_image;
    p_eglDestroyImage = destroy_image;
    p_glEGLImageTargetTexture2DOES = image_texture;
    struct x12_view v = {0,0,3,2};
    struct x12_rect full = {0,0,3,2};
    uint32_t src[] = {0xff123456,0x80600201,0,0xfffc6743,0x40112233,0xffffffff};
    uint32_t base[] = {0xff251350,0xff123405,0xff556677,0xff904316,0xff123423,0xff567890};
    struct x12_bufref bg = {0,3,2,12,X12_FORMAT_XRGB8888,(uint8_t *)base,-1,0};
    client_fd = open("/dev/zero", O_RDONLY);
    assert(client_fd >= 0);
    struct x12_bufref r = {0,3,2,12,X12_FORMAT_ARGB8888,NULL,client_fd,0};
    for (int i = 0; i < 6; i++)
        for (int k = 0; k < 4; k++)
            rgba[i*4+k] = src[i] >> (k == 3 ? 24 : (2-k)*8);
    r.modifier = 1;
    assert(!x12_gpu_import(&r) && !imported && native_fence() == -1);
    extensions_on = 1;
    uint64_t mods[] = {0, IMPLICIT_MOD, 0x0300000012345678ULL,
                       0x02000000abcdef98ULL, 0x0100000000000001ULL};
    for (int j = 0; j < 5; j++) {
        r.modifier = modifier = mods[j];
        r.format = j%2 ? X12_FORMAT_XRGB8888 : X12_FORMAT_ARGB8888;
        uint32_t ref[6], out[6];
        memcpy(ref, base, sizeof ref);
        struct x12_bufref cpu = r;
        cpu.pixels = (uint8_t *)src;
        x12_cpu_blend_view(ref, 3, 2, &v, &cpu, 256, &full);
        uint32_t tex = x12_gpu_import(&r);
        assert(tex && imported == j + 1);
        x12_gpu_drop_import(tex);
        tex = x12_gpu_import(&r);
        assert(tex && imported == j + 1);
        x12_gpu_fill(&full, 1);
        assert(x12_gpu_blend(&v, &bg, 256, &full, 1));
        assert(x12_gpu_draw_source(&v, &r, 256, &full, 1, 0, tex));
        x12_gpu_drop_import(tex);
        x12_gpu_readback((uint8_t *)out, 12);
        assert(!memcmp(ref, out, sizeof ref) && p_glGetError() == GL_NO_ERROR);
    }
    p_eglGetProcAddress = proc;
    p_glFlush = flush_test;
    int fd = native_fence();
    assert(fd >= 0 && flushed == 1 && !sync_alive);
    close(fd);
    close(client_fd);
    x12_gpu_shutdown();
    assert(imported == destroyed && dma_bytes == 0);
    puts("GLES DMA-BUF import: PASS (real shader, simulated import, modifiers and fence)");
}
