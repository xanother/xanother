// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "../src/render/gpu.c"
static int created_fd = -1, image_ok, fbo_ok, reads;
static struct gbm_bo *fake_create(struct gbm_device *dev, uint32_t w, uint32_t h, uint32_t format, uint32_t flags) {
    (void)dev; (void)w; (void)h; (void)format; (void)flags; return (struct gbm_bo *)(uintptr_t)1;
}
static uint32_t fake_format(struct gbm_bo *bo) { (void)bo; return GBM_FORMAT_XRGB8888; }
static uint32_t fake_stride(struct gbm_bo *bo) { (void)bo; return 16; }
static int fake_fd(struct gbm_bo *bo) { (void)bo; created_fd = dup(STDERR_FILENO); return created_fd; }
static const char *fake_query(EGLDisplay display, EGLint name) {
    (void)display; (void)name; return "EGL_EXT_image_dma_buf_import";
}
static EGLImageKHR fake_image(EGLDisplay d, EGLContext c, EGLenum t, EGLClientBuffer b, const EGLint *a) {
    (void)d; (void)c; (void)t; (void)b; (void)a; return image_ok ? (EGLImageKHR)(uintptr_t)1 : EGL_NO_IMAGE_KHR;
}
static EGLBoolean fake_destroy(EGLDisplay d, EGLImageKHR image) { (void)d; (void)image; return EGL_TRUE; }
static void fake_gen(GLsizei n, GLuint *ids) { (void)n; *ids = 7; }
static void fake_bind_texture(GLenum target, GLuint id) { (void)target; (void)id; }
static void fake_param(GLenum target, GLenum param, GLint value) { (void)target; (void)param; (void)value; }
static void fake_image_target(GLenum target, void *image) { (void)target; (void)image; }
static void fake_bind_framebuffer(GLenum target, GLuint id) { (void)target; (void)id; }
static void fake_framebuffer_texture(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {
    (void)target; (void)attachment; (void)textarget; (void)texture; (void)level;
}
static GLenum fake_status(GLenum target) { (void)target; return fbo_ok ? GL_FRAMEBUFFER_COMPLETE : 0; }
static GLenum fake_error(void) { return GL_NO_ERROR; }
static void fake_read(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *out) {
    (void)x; (void)y; (void)h; (void)fmt; (void)type; ++reads; memset(out, 0x5a, (size_t)w * 4);
}
static unsigned generated, deleted;
static void gen_tex(GLsizei n, GLuint *ids) { assert(n==1); *ids=++generated; }
static void del_tex(GLsizei n, const GLuint *ids) { assert(n==1 && *ids); deleted++; }
static void active_tex(GLenum unit) { (void)unit; }
int main(void) {
    p_gbm_bo_create = fake_create; p_gbm_bo_get_format = fake_format;
    p_gbm_bo_get_stride = fake_stride; p_gbm_bo_get_fd = fake_fd;
    p_eglQueryString = fake_query; p_eglCreateImageKHR = fake_image;
    p_eglDestroyImage = fake_destroy; p_glEGLImageTargetTexture2DOES = fake_image_target;
    p_glGenTextures = fake_gen; p_glBindTexture = fake_bind_texture; p_glTexParameteri = fake_param;
    p_glBindFramebuffer = fake_bind_framebuffer; p_glFramebufferTexture2D = fake_framebuffer_texture;
    p_glCheckFramebufferStatus = fake_status; p_glGetError = fake_error; p_glReadPixels = fake_read;
    int outfd = 99; uint32_t stride = 99;
    image_ok = 0;
    assert(!allocate_slot(0, 4, 2, GBM_FORMAT_XRGB8888, &outfd, &stride, NULL));
    assert(outfd == -1 && stride == 0 && fcntl(created_fd, F_GETFD) == -1 && errno == EBADF);
    image_ok = 1; fbo_ok = 0; outfd = 99;
    assert(!allocate_slot(0, 4, 2, GBM_FORMAT_XRGB8888, &outfd, &stride, NULL));
    assert(outfd == -1 && fcntl(created_fd, F_GETFD) == -1 && errno == EBADF);
    fbo_ok = 1;
    assert(allocate_slot(0, 4, 2, GBM_FORMAT_XRGB8888, &outfd, &stride, NULL));
    assert(outfd >= 0 && stride == 16 && fcntl(outfd, F_GETFD) >= 0);
    close(outfd);
    ready = 1; canvas_w = 4; canvas_h = 2;
    uint8_t bytes[48]; memset(bytes, 0xcc, sizeof bytes);
    assert(!x12_gpu_present_readback(0, NULL, 16));
    assert(!x12_gpu_present_readback(0, bytes, 15) && reads == 0);
    assert(x12_gpu_present_readback(0, bytes, 20) && reads == 2);
    assert(bytes[16] == 0xcc && bytes[19] == 0xcc && bytes[36] == 0xcc);
    assert(!x12_gpu_unorm_probe(NULL, 16));
    x12_gpu_readback_rect(bytes, 16, NULL);
    canvas_ok = 1;
    p_glActiveTexture = active_tex;
    p_glGenTextures = gen_tex;
    p_glDeleteTextures = del_tex;
    struct x12_bufref ref = {.dmabuf_fd=STDERR_FILENO, .width=4, .height=2,
        .stride=16, .format=X12_FORMAT_XRGB8888};
    for (int i=0; i<CACHE_SLOTS; i++) {
        ref.stride = 16+4*i;
        assert(x12_gpu_import(&ref)==(unsigned)i+1);
    }
    ref.stride=16;
    assert(x12_gpu_import(&ref)==1 && generated==CACHE_SLOTS);
    x12_gpu_drop_import(1);
    ref.stride=256;
    assert(x12_gpu_import(&ref)==CACHE_SLOTS+1 && !deleted);
    x12_gpu_drop_import(CACHE_SLOTS+1);
    assert(deleted==1);
    x12_gpu_drop_import(1);
    assert(x12_gpu_import(&ref)==CACHE_SLOTS+2 && deleted==2);
    x12_gpu_drop_import(CACHE_SLOTS+2);
    for (int i=1;i<CACHE_SLOTS;i++) x12_gpu_drop_import(i+1);
    for (int i=0;i<CACHE_SLOTS;i++) discard_image(&images[i]);
    assert(!dma_bytes && generated==deleted);
    return 0;
}
