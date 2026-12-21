// Copyright (c) lezginskiy <xanother-x12@proton.me>
// Copyright (c) fluent1s (akemi) <m1st1kad3ad1y@gmail.com>
// SPDX-License-Identifier: MIT

#include "gpu.h"
#include "backend.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>

#include <gbm.h>
#include <sys/stat.h>

// platform and device enums the build headers may predate, the values
// are fixed by the extensions and never change
#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D4
#endif
#ifndef EGL_PLATFORM_DEVICE_EXT
#define EGL_PLATFORM_DEVICE_EXT 0x313F
#endif
#ifndef EGL_DRM_DEVICE_FILE_EXT
#define EGL_DRM_DEVICE_FILE_EXT 0x3233
#endif
#ifndef EGL_EXT_device_enumeration
#define EGL_EXT_device_enumeration 1
typedef void *EGLDeviceINTC;
typedef EGLBoolean (*PFNEGLQUERYDEVICESEXTPROC)(EGLint max_devices,
                                                EGLDeviceINTC *devices,
                                                EGLint *num_devices);
typedef const char *(*PFNEGLQUERYDEVICESTRINGEXTPROC)(EGLDeviceINTC device,
                                                      EGLint name);
#endif

#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif

// the gl canvas engine: the composite pass blends client buffers into a
// gpu canvas with the same integer premultiplied math the cpu path uses,
// so pixels stay bit exact across both paths. every entry point resolves
// through dlopen at init, the binary carries no hard gl dependency - a
// box without libegl runs the cpu blend path and nothing else changes

#define X12_EGL_SYMS(X)                                                        \
    X(p_eglGetProcAddress, "eglGetProcAddress",                                \
      __eglMustCastToProperFunctionPointerType, (const char *))                \
    X(p_eglGetDisplay, "eglGetDisplay", EGLDisplay,                            \
      (EGLNativeDisplayType))                                                  \
    X(p_eglInitialize, "eglInitialize", EGLBoolean,                            \
      (EGLDisplay, EGLint *, EGLint *))                                        \
    X(p_eglChooseConfig, "eglChooseConfig", EGLBoolean,                        \
      (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))             \
    X(p_eglCreateContext, "eglCreateContext", EGLContext,                      \
      (EGLDisplay, EGLConfig, EGLContext, const EGLint *))                     \
    X(p_eglCreatePbufferSurface, "eglCreatePbufferSurface", EGLSurface,        \
      (EGLDisplay, EGLConfig, const EGLint *))                                 \
    X(p_eglMakeCurrent, "eglMakeCurrent", EGLBoolean,                          \
      (EGLDisplay, EGLSurface, EGLSurface, EGLContext))                        \
    X(p_eglQueryString, "eglQueryString", const char *,                        \
      (EGLDisplay, EGLint))                                                    \
    X(p_eglTerminate, "eglTerminate", EGLBoolean, (EGLDisplay))

#define X12_GL_SYMS(X)                                                         \
    X(p_glGetString, "glGetString", const GLubyte *, (GLenum))                \
    X(p_glGetError, "glGetError", GLenum, (void))                               \
    X(p_glCheckFramebufferStatus, "glCheckFramebufferStatus", GLenum, (GLenum)) \
    X(p_glCreateShader, "glCreateShader", GLuint, (GLenum))                    \
    X(p_glShaderSource, "glShaderSource", void,                                \
      (GLuint, GLsizei, const char *const *, const GLint *))                   \
    X(p_glCompileShader, "glCompileShader", void, (GLuint))                    \
    X(p_glGetShaderiv, "glGetShaderiv", void,                                  \
      (GLuint, GLenum, GLint *))                                               \
    X(p_glGetShaderInfoLog, "glGetShaderInfoLog", void,                        \
      (GLuint, GLsizei, GLsizei *, char *))                                    \
    X(p_glDeleteShader, "glDeleteShader", void, (GLuint))                      \
    X(p_glCreateProgram, "glCreateProgram", GLuint, (void))                    \
    X(p_glAttachShader, "glAttachShader", void, (GLuint, GLuint))              \
    X(p_glLinkProgram, "glLinkProgram", void, (GLuint))                        \
    X(p_glGetProgramiv, "glGetProgramiv", void,                                \
      (GLuint, GLenum, GLint *))                                               \
    X(p_glGetProgramInfoLog, "glGetProgramInfoLog", void,                      \
      (GLuint, GLsizei, GLsizei *, char *))                                    \
    X(p_glDeleteProgram, "glDeleteProgram", void, (GLuint))                    \
    X(p_glGetUniformLocation, "glGetUniformLocation", GLint,                    \
      (GLuint, const char *))                                                  \
    X(p_glUseProgram, "glUseProgram", void, (GLuint))                          \
    X(p_glUniform1i, "glUniform1i", void, (GLint, GLint))                      \
    X(p_glUniform1f, "glUniform1f", void, (GLint, GLfloat))                    \
    X(p_glUniform2i, "glUniform2i", void, (GLint, GLint, GLint))               \
    X(p_glUniform4i, "glUniform4i", void,                                      \
      (GLint, GLint, GLint, GLint, GLint))                                     \
    X(p_glUniform4f, "glUniform4f", void,                                      \
      (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                             \
    X(p_glGenVertexArrays, "glGenVertexArrays", void, (GLsizei, GLuint *))     \
    X(p_glBindVertexArray, "glBindVertexArray", void, (GLuint))                \
    X(p_glDeleteVertexArrays, "glDeleteVertexArrays", void,                    \
      (GLsizei, const GLuint *))                                               \
    X(p_glGenFramebuffers, "glGenFramebuffers", void, (GLsizei, GLuint *))     \
    X(p_glBindFramebuffer, "glBindFramebuffer", void, (GLenum, GLuint))        \
    X(p_glDeleteFramebuffers, "glDeleteFramebuffers", void,                    \
      (GLsizei, const GLuint *))                                               \
    X(p_glFramebufferRenderbuffer, "glFramebufferRenderbuffer", void,          \
      (GLenum, GLenum, GLenum, GLuint))                                        \
    X(p_glFramebufferTexture2D, "glFramebufferTexture2D", void,                \
      (GLenum, GLenum, GLenum, GLuint, GLint))                                 \
    X(p_glGenRenderbuffers, "glGenRenderbuffers", void, (GLsizei, GLuint *))   \
    X(p_glBindRenderbuffer, "glBindRenderbuffer", void, (GLenum, GLuint))      \
    X(p_glDeleteRenderbuffers, "glDeleteRenderbuffers", void,                  \
      (GLsizei, const GLuint *))                                               \
    X(p_glRenderbufferStorage, "glRenderbufferStorage", void,                  \
      (GLenum, GLenum, GLsizei, GLsizei))                                      \
    X(p_glGenTextures, "glGenTextures", void, (GLsizei, GLuint *))             \
    X(p_glBindTexture, "glBindTexture", void, (GLenum, GLuint))                \
    X(p_glDeleteTextures, "glDeleteTextures", void, (GLsizei, const GLuint *)) \
    X(p_glTexImage2D, "glTexImage2D", void,                                    \
      (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,          \
       const void *))                                                          \
    X(p_glTexSubImage2D, "glTexSubImage2D", void,                              \
      (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum,          \
       const void *))                                                          \
    X(p_glTexParameteri, "glTexParameteri", void, (GLenum, GLenum, GLint))     \
    X(p_glPixelStorei, "glPixelStorei", void, (GLenum, GLint))                 \
    X(p_glCopyTexSubImage2D, "glCopyTexSubImage2D", void,                      \
      (GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei))           \
    X(p_glViewport, "glViewport", void, (GLint, GLint, GLsizei, GLsizei))      \
    X(p_glReadPixels, "glReadPixels", void,                                    \
      (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                \
    X(p_glActiveTexture, "glActiveTexture", void, (GLenum))                    \
    X(p_glDrawArrays, "glDrawArrays", void, (GLenum, GLint, GLsizei))          \
    X(p_glFlush, "glFlush", void, (void)) \
    X(p_glFinish, "glFinish", void, (void))

#define X12_SYM_PTR(name, raw, ret, params) static ret (*name) params;
X12_EGL_SYMS(X12_SYM_PTR)
X12_GL_SYMS(X12_SYM_PTR)
#undef X12_SYM_PTR

#define X12_GBM_SYMS(X)                                                        \
    X(p_gbm_create_device, "gbm_create_device", struct gbm_device *, (int))    \
    X(p_gbm_device_destroy, "gbm_device_destroy", void,                        \
      (struct gbm_device *))                                                   \
    X(p_gbm_bo_create, "gbm_bo_create", struct gbm_bo *,                       \
      (struct gbm_device *, uint32_t, uint32_t, uint32_t, uint32_t))           \
    X(p_gbm_bo_get_format, "gbm_bo_get_format", uint32_t, (struct gbm_bo *))   \
    X(p_gbm_bo_get_fd, "gbm_bo_get_fd", int, (struct gbm_bo *))                \
    X(p_gbm_bo_get_stride, "gbm_bo_get_stride", uint32_t, (struct gbm_bo *))   \
    X(p_gbm_bo_destroy, "gbm_bo_destroy", void, (struct gbm_bo *))

#define X12_SYM_PTR(name, raw, ret, params) static ret (*name) params;
X12_GBM_SYMS(X12_SYM_PTR)
#undef X12_SYM_PTR

static uint64_t (*p_gbm_bo_get_modifier)(struct gbm_bo *);
static int (*p_gbm_bo_get_plane_count)(struct gbm_bo *);
static uint32_t (*p_gbm_bo_get_offset)(struct gbm_bo *, int);

// optional entry points: their absence degrades specific paths rather
// than the engine
static EGLImageKHR (*p_eglCreateImageKHR)(EGLDisplay, EGLContext, EGLenum,
                                          EGLClientBuffer, const EGLint *);
static EGLBoolean (*p_eglDestroyImage)(EGLDisplay, EGLImageKHR);
// the egl image texture hook lives in the es extension headers some
// installs trim, the plain signature carries it
typedef void (*x12_gl_image_tex2d)(GLenum, void *);
static x12_gl_image_tex2d p_glEGLImageTargetTexture2DOES;

static void *lib_egl, *lib_gl, *lib_gbm;
static struct gbm_device *gbm_dev;
static int gbm_fd = -1;
static EGLDisplay dpy;
static EGLContext ctx;
static EGLSurface surf;
static int ready;
// a context without a canvas sized to the screen paints nothing: the
// compositor reads ready and falls back to the cpu blend unless both
// came up
static int canvas_ok;

static uint32_t canvas_w, canvas_h;
static GLuint prog, fill_prog, copy_prog, vao;
static GLuint out_rb, dst_tex, src_tex;
static int history_dirty;
static GLint u_dma, u_imported;
static GLint u_opaque, u_rect, u_origin, u_h;
static GLint u_src_size, u_scale_f, u_view;
static GLuint fbo, copy_fbo;
static GLint u_src, u_dst, u_rect_fill;
static GLint u_copy_offset, u_copy_swap, u_copy_src, u_copy_rect;
static uint32_t src_w_cur, src_h_cur;

// one pair of scanout bos per present setup, the composite folds into
// the back one and the backend flips it to the crtc
struct x12_pres_bo {
    struct gbm_bo *bo;
    uint64_t modifier;
    EGLImageKHR img;
    GLuint tex;
    uint32_t stride;
    uint32_t format;
};
static struct x12_pres_bo pres[2 * X12_GPU_HEADS];
static struct x12_gpu_frame local[2][X12_GPU_HEADS];
static int split;
const struct x12_gpu_frame *x12_gpu_heads(int slot) {
    return split && (unsigned)slot < 2 ? local[slot] : NULL;
}
static uint32_t pres_w, pres_h;

static const char *vert_src =
    "#version 300 es\n"
    "uniform vec4 u_rect;\n"
    "void main() {\n"
    "    vec2 p = vec2(gl_VertexID == 1 || gl_VertexID == 2 ? 1.0 : 0.0,\n"
    "                  gl_VertexID == 2 || gl_VertexID == 3 ? 1.0 : 0.0);\n"
    "    gl_Position = vec4(u_rect.x + p.x * u_rect.z,\n"
    "                       u_rect.y + p.y * u_rect.w, 0.0, 1.0);\n"
    "}\n";

// the blend math is the cpu contract in uint form: premultiplied add
// with truncating division - float division would round differently
// and the contract test would catch it immediately
static const char *frag_src =
    "#version 300 es\n"
    "precision highp int;\n"
    "precision highp usampler2D;\n"
    "precision highp float;\n"
    "uniform highp sampler2D u_dma;\n"
    "uniform int u_imported;\n"
    "uniform usampler2D u_src;\n"
    "uniform usampler2D u_dst;\n"
    "uniform int u_opaque;\n"
    "uniform ivec2 u_origin;\n"
    "uniform ivec2 u_src_size;\n"
    "uniform ivec4 u_view;\n"
    "uniform float u_scale;\n"
    "uniform float u_h;\n"
    "out uvec4 color;\n"
    "void main() {\n"
    "    ivec2 c = ivec2(int(gl_FragCoord.x), int(gl_FragCoord.y));\n"
    "    // the canvas is top down, the frag coord bottom up\n"
    "    int yt = int(u_h) - 1 - c.y;\n"
    "    // the view rect bounds the blend like the cpu path clips it,\n"
    "    // everything outside keeps the old content\n"
    "    if (c.x < u_view.x || yt < u_view.y ||\n"
    "        c.x >= u_view.x + u_view.z || yt >= u_view.y + u_view.w) {\n"
    "        color = texelFetch(u_dst, c, 0);\n"
    "        return;\n"
    "    }\n"
    "    ivec2 t = ivec2(float(c.x - u_origin.x) * u_scale,\n"
    "                    float(yt - u_origin.y) * u_scale);\n"
    "    if (t.x < 0 || t.y < 0 || t.x >= u_src_size.x ||\n"
    "        t.y >= u_src_size.y) {\n"
    "        color = texelFetch(u_dst, c, 0);\n"
    "        return;\n"
    "    }\n"
    "    uvec4 s = u_imported != 0\n"
    "        ? uvec4(texelFetch(u_dma, t, 0).bgra * 255.0 + 0.5)\n"
    "        : texelFetch(u_src, t, 0);\n"
    "    if (u_opaque == 1) { color = uvec4(s.rgb,255u); return; }\n"
    "    if (u_opaque == 2) {\n"
    "        highp uint w=s.r|(s.g<<8u)|(s.b<<16u)|(s.a<<24u);\n"
    "        vec3 v=pow(vec3(uvec3(w>>20u,w>>10u,w)&1023u)/1023.,vec3(32./2523.));\n"
    "        v=10000.*pow(max(v-3424./4096.,0.)/(2413./128.-2392./128.*v),vec3(16384./2610.));\n"
    "        v=mat3(1.66049,-.12455,-.01815,-.58764,1.1329,-.10058,-.07285,-.00835,1.11873)*v;\n"
    "        v=clamp(v*1.1/(100.+max(0.,max(v.r,max(v.g,v.b)))),0.,1.);\n"
    "        v=mix(1.055*pow(v,vec3(1./2.4))-.055,12.92*v,lessThanEqual(v,vec3(.0031308)));\n"
    "        color=uvec4(uvec3(v.bgr*255.+.5),255u); return;\n"
    "    }\n"
    "    uvec4 d=texelFetch(u_dst,c,0);\n"
    "    uint a = s.a;\n"
    "    uint inv = 255u - a;\n"
    "    uvec3 o = s.rgb + d.rgb * inv / 255u;\n"
    "    uint oa = a + d.a * inv / 255u;\n"
    "    color = uvec4(o, oa);\n"
    "}\n";

static const char *fill_src =
    "#version 300 es\n"
    "precision highp float;\n"
    "out uvec4 color;\n"
    "void main() { color = uvec4(0u, 0u, 0u, 255u); }\n";

// the canvas holds wire bytes in fixed point integer form, the scanout
// pass renders them unorm; v/255.0 normalized and rounded back is the
// same byte. For display BOs convert BGR to RGB and reverse GL row order.
// The diagnostic unorm probe keeps the original wire layout.
static const char *copy_src =
    "#version 300 es\n"
    "precision highp usampler2D;\n"
    "precision highp float;\n"
    "uniform usampler2D u_canvas;\n"
    "uniform highp ivec2 u_offset;\n"
    "uniform int u_swap;\n"
    "out vec4 color;\n"
    "void main() {\n"
    "    ivec2 c = ivec2(int(gl_FragCoord.x), int(gl_FragCoord.y));\n"
    "    c += u_offset;\n"
    "    if (u_swap == 1) c.y = textureSize(u_canvas, 0).y - 1 - c.y;\n"
    "    uvec4 v = texelFetch(u_canvas, c, 0);\n"
    "    vec3 rgb = u_swap == 1 ? vec3(v.bgr) : vec3(v.rgb);\n"
    "    color = vec4(rgb, float(v.a)) / 255.0;\n"
    "}\n";

static GLuint make_shader(GLenum type, const char *src) {
    GLuint sh = p_glCreateShader(type);
    p_glShaderSource(sh, 1, &src, 0);
    p_glCompileShader(sh);
    GLint ok = 0;
    p_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        p_glGetShaderInfoLog(sh, sizeof log, 0, log);
        fprintf(stderr, "gpu engine: shader compile failed: %s\n", log);
        p_glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint make_program(const char *vs_src, const char *fs_src) {
    GLuint vs = make_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = make_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        return 0;
    }
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, vs);
    p_glAttachShader(p, fs);
    p_glLinkProgram(p);
    p_glDeleteShader(vs);
    p_glDeleteShader(fs);
    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        p_glGetProgramInfoLog(p, sizeof log, 0, log);
        fprintf(stderr, "gpu engine: link failed: %s\n", log);
        return 0;
    }
    return p;
}

// a missing entry point means the installed gl stack does not match the
// headers this file was built against, the engine refuses to run rather
// than calling a null pointer mid frame
static int resolve_syms(void) {
    // The server owns this GL context; the separate X11 bridge loads its
    // own GL stack. Do not export these symbols to unrelated modules.
    lib_egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    lib_gl = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!lib_egl || !lib_gl) {
        return 0;
    }
#define X12_SYM_LOAD_EGL(name, raw, ret, params)                               \
    name = (ret(*)params)dlsym(lib_egl, raw);                                  \
    if (!name) {                                                               \
        return 0;                                                              \
    }
#define X12_SYM_LOAD_GL(name, raw, ret, params)                                \
    name = (ret(*)params)dlsym(lib_gl, raw);                                   \
    if (!name) {                                                               \
        return 0;                                                              \
    }
    X12_EGL_SYMS(X12_SYM_LOAD_EGL)
    X12_GL_SYMS(X12_SYM_LOAD_GL)
#undef X12_SYM_LOAD_EGL
#undef X12_SYM_LOAD_GL
    // glvnd does not export the khr entry point to dlsym, the proc
    // address hook hands it through with the display bound
    p_eglCreateImageKHR = (EGLImageKHR(*)(EGLDisplay, EGLContext, EGLenum,
                                          EGLClientBuffer, const EGLint *))
                              p_eglGetProcAddress("eglCreateImageKHR");
    p_eglDestroyImage = (EGLBoolean(*)(EGLDisplay, EGLImageKHR)) dlsym(
        lib_egl, "eglDestroyImage");
    if (!p_eglDestroyImage) {
        p_eglDestroyImage = (EGLBoolean(*)(EGLDisplay, EGLImageKHR))
                                p_eglGetProcAddress("eglDestroyImageKHR");
    }
    p_glEGLImageTargetTexture2DOES =
        (x12_gl_image_tex2d)p_eglGetProcAddress("glEGLImageTargetTexture2DOES");
    return 1;
}

// the dma import hooks of the gbm present ride here, their absence
// degrades the present to the cpu path only
static int resolve_gbm(void) {
    lib_gbm = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib_gbm) {
        return 0;
    }
#define X12_SYM_LOAD_GBM(name, raw, ret, params)                               \
    name = (ret(*)params)dlsym(lib_gbm, raw);                                  \
    if (!name) {                                                               \
        return 0;                                                              \
    }
    X12_GBM_SYMS(X12_SYM_LOAD_GBM)
#undef X12_SYM_LOAD_GBM
    p_gbm_bo_get_modifier = dlsym(lib_gbm, "gbm_bo_get_modifier");
    p_gbm_bo_get_plane_count = dlsym(lib_gbm, "gbm_bo_get_plane_count");
    p_gbm_bo_get_offset = dlsym(lib_gbm, "gbm_bo_get_offset");
    return 1;
}

// drives one display through config, context and make current, programs
// included. any failure terminates the display, the caller tries its
// next candidate
static int build_context(EGLDisplay d) {
    if (!p_eglInitialize(d, 0, 0)) {
        fprintf(stderr, "gpu engine: egl initialize failed\n");
        return 0;
    }
    static const EGLint ctx_attr[] = {
        EGL_CONTEXT_MAJOR_VERSION,
        3,
        EGL_CONTEXT_MINOR_VERSION,
        0,
        EGL_NONE,
    };
    static const EGLint cfg_attr[] = {
        // surface type zero matches every config, the gbm platform has
        // no pbuffer configs and the context goes surfaceless there
        EGL_SURFACE_TYPE,
        0,
        EGL_RENDERABLE_TYPE,
        EGL_OPENGL_ES3_BIT,
        EGL_NONE,
    };
    EGLConfig cfg;
    EGLint n = 0;
    if (!p_eglChooseConfig(d, cfg_attr, &cfg, 1, &n) || n < 1) {
        fprintf(stderr, "gpu engine: no config\n");
        goto fail;
    }
    ctx = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT) {
        fprintf(stderr, "gpu engine: no context\n");
        goto fail;
    }
    static const EGLint pb_attr[] = {
        EGL_WIDTH,
        16,
        EGL_HEIGHT,
        16,
        EGL_NONE,
    };
    surf = p_eglCreatePbufferSurface(d, cfg, pb_attr);
    if (surf != EGL_NO_SURFACE &&
        !p_eglMakeCurrent(d, surf, surf, ctx) &&
        strstr(p_eglQueryString(d, EGL_EXTENSIONS),
               "EGL_KHR_surfaceless_context")) {
        surf = EGL_NO_SURFACE;
    }
    if (!p_eglMakeCurrent(d, surf, surf, ctx)) {
        fprintf(stderr, "gpu engine: no current\n");
        goto fail;
    }
    prog = make_program(vert_src, frag_src);
    fill_prog = make_program(vert_src, fill_src);
    copy_prog = make_program(vert_src, copy_src);
    if (!prog || !fill_prog || !copy_prog) {
        goto fail;
    }
    u_dma = p_glGetUniformLocation(prog, "u_dma");
    u_imported = p_glGetUniformLocation(prog, "u_imported");
    u_src = p_glGetUniformLocation(prog, "u_src");
    u_dst = p_glGetUniformLocation(prog, "u_dst");
    u_opaque = p_glGetUniformLocation(prog, "u_opaque");
    u_rect = p_glGetUniformLocation(prog, "u_rect");
    u_origin = p_glGetUniformLocation(prog, "u_origin");
    u_h = p_glGetUniformLocation(prog, "u_h");
    u_src_size = p_glGetUniformLocation(prog, "u_src_size");
    u_scale_f = p_glGetUniformLocation(prog, "u_scale");
    u_view = p_glGetUniformLocation(prog, "u_view");
    u_rect_fill = p_glGetUniformLocation(fill_prog, "u_rect");
    u_copy_offset = p_glGetUniformLocation(copy_prog, "u_offset");
    u_copy_swap = p_glGetUniformLocation(copy_prog, "u_swap");
    u_copy_src = p_glGetUniformLocation(copy_prog, "u_canvas");
    u_copy_rect = p_glGetUniformLocation(copy_prog, "u_rect");
    p_glGenVertexArrays(1, &vao);
    p_glBindVertexArray(vao);
    p_glGenFramebuffers(1, &copy_fbo);
    fprintf(stderr, "gpu engine: GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s\n",
            p_glGetString(GL_VENDOR), p_glGetString(GL_RENDERER),
            p_glGetString(GL_VERSION));
    if (getenv("X12_GDM_SESSION")) {
        const char *name = (const char *)p_glGetString(GL_RENDERER);
        if (!name || strcasestr(name, "llvmpipe") || strcasestr(name, "softpipe") ||
            strcasestr(name, "swrast") || strcasestr(name, "software rasterizer") ||
            strcasestr(name, "swiftshader")) {
            fprintf(stderr, "gpu engine: software renderer refused for GDM GPU session\n");
            goto fail;
        }
    }
    ready = 1;
    return 1;
fail:
    p_eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    p_eglTerminate(d);
    ctx = EGL_NO_CONTEXT;
    surf = EGL_NO_SURFACE;
    prog = fill_prog = copy_prog = 0;
    return 0;
}

// raw drm version probe, this file stays free of libdrm include
// paths the same way the fourcc tags do
struct x12_drm_version {
    int version_major;
    int version_minor;
    int version_patchlevel;
    size_t name_len;
    char *name;
    size_t date_len;
    char *date;
    size_t desc_len;
    char *desc;
};
#define X12_DRM_IOCTL_VERSION _IOWR('d', 0, struct x12_drm_version)

// the driver name behind a drm fd, empty when the ioctl does not come
// through. a nvidia card runs the whole pipeline only with nvidia-drm
// modeset=1 and its gbm backend in place, the log says so out loud
// instead of a mystery fallback to the cpu path
static int log_drm_driver(int fd, const char *node) {
    char name[64] = {0};
    char scratch[256] = {0};
    struct x12_drm_version v;
    memset(&v, 0, sizeof v);
    v.name = name;
    v.name_len = sizeof name - 1;
    v.date = scratch;
    v.date_len = 127;
    v.desc = scratch + 128;
    v.desc_len = 127;
    if (ioctl(fd, X12_DRM_IOCTL_VERSION, &v) != 0) {
        return 0;
    }
    fprintf(stderr, "gpu engine: drm driver %s on %s\n", name,
            node ? node : "default");
    if (strstr(name, "nvidia")) {
        fprintf(stderr,
                "gpu engine: nvidia needs nvidia-drm modeset=1 for scanout "
                "and the nvidia gbm backend for the present pair\n");
    }
    return 1;
}

// the egl device enumeration is the path for drivers whose render
// node does not do gbm, the nvidia stack is the common case. the
// display comes off EGL_PLATFORM_DEVICE_EXT, the present bos still
// need a gbm device and the scanout pair falls back to the cpu path
// without one
static int try_device_display(const char *node,
                              PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform) {
    PFNEGLQUERYDEVICESEXTPROC query_devices =
        (PFNEGLQUERYDEVICESEXTPROC) p_eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_string =
        (PFNEGLQUERYDEVICESTRINGEXTPROC) p_eglGetProcAddress(
            "eglQueryDeviceStringEXT");
    if (!query_devices || !query_string || !get_platform) {
        return 0;
    }
    EGLDeviceEXT devices[8];
    EGLint n = 0;
    if (!query_devices(8, devices, &n) || n <= 0) {
        return 0;
    }
    // the node names the device when given, otherwise the first one
    // with a drm device file wins
    EGLDeviceEXT picked = NULL;
    char picked_file[64] = {0};
    for (EGLint i = 0; i < n && !picked; i++) {
        const char *file = query_string(devices[i], EGL_DRM_DEVICE_FILE_EXT);
        if (!file || !*file) {
            continue;
        }
        if (node) {
            const char *render = query_string(devices[i], EGL_DRM_RENDER_NODE_FILE_EXT);
            struct stat want, got;
            if (stat(node, &want) || !S_ISCHR(want.st_mode) ||
                ((stat(file, &got) || got.st_rdev != want.st_rdev) &&
                 (!render || stat(render, &got) || got.st_rdev != want.st_rdev))) {
                continue;
            }
        }
        picked = devices[i];
        snprintf(picked_file, sizeof picked_file, "%s", file);
    }
    if (!picked) {
        return 0;
    }
    dpy = get_platform(EGL_PLATFORM_DEVICE_EXT, picked, NULL);
    if (dpy == EGL_NO_DISPLAY || !build_context(dpy)) {
        dpy = EGL_NO_DISPLAY;
        return 0;
    }
    fprintf(stderr, "gpu engine: context on egl device %s\n", picked_file);
    return 1;
}

int x12_gpu_init(const char *node) {
    if (!resolve_syms()) {
        fprintf(stderr, "gpu engine: no usable gl stack, cpu blend path\n");
        return 0;
    }
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC) p_eglGetProcAddress(
            "eglGetPlatformDisplayEXT");
    // the gbm display of the render node puts the context on the same
    // device the scanout bos allocate on, a foreign context would
    // refuse their import; the surfaceless mesa display is the headless
    // path and the fallback
    if (node && resolve_gbm()) {
        gbm_fd = open(node, O_RDWR | O_CLOEXEC);
        if (gbm_fd >= 0 && !log_drm_driver(gbm_fd, node)) {
            fprintf(stderr, "gpu engine: invalid DRM device %s, cpu path\n", node);
            close(gbm_fd);
            gbm_fd = -1;
            return 0;
        }
        if (gbm_fd >= 0) {
            gbm_dev = p_gbm_create_device(gbm_fd);
        }
        if (gbm_dev && get_platform) {
            // nvidia ships a gbm backend behind the khr enum, mesa
            // answers the mesa one: both are tried before the display
            // gives up on the node
            dpy = get_platform(EGL_PLATFORM_GBM_MESA, gbm_dev, NULL);
            if (dpy == EGL_NO_DISPLAY) {
                dpy = get_platform(EGL_PLATFORM_GBM_KHR, gbm_dev, NULL);
            }
            if (dpy != EGL_NO_DISPLAY && build_context(dpy)) {
                fprintf(stderr, "gpu engine: context on %s\n", node);
                return 1;
            }
            dpy = EGL_NO_DISPLAY;
        }
        if (gbm_dev) {
            p_gbm_device_destroy(gbm_dev);
            gbm_dev = 0;
        }
        if (gbm_fd >= 0) {
            close(gbm_fd);
            gbm_fd = -1;
        }
    }
    // the device enumeration sits between the node and the
    // surfaceless fallback: a driver without a usable gbm still gets
    // its real gpu for the canvas instead of dropping to llvmpipe
    if (try_device_display(node, get_platform)) {
        return 1;
    }
    if (node) {
        fprintf(stderr, "gpu engine: cannot use %s, cpu path\n", node);
        return 0;
    }
    if (get_platform) {
        dpy = get_platform(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY,
                           NULL);
    }
    if (dpy == EGL_NO_DISPLAY) {
        dpy = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    if (dpy == EGL_NO_DISPLAY) {
        return 0;
    }
    return build_context(dpy);
}

// A zero serial selects the original scratch texture. Only committed
// surfaces have stable generations. Never key by a buffer address or id.
#define CACHE_SLOTS 8
#define CACHE_LIMIT (64u * 1024u * 1024u)
struct source_slot {
    GLuint texture;
    uint32_t w, h;
    uint64_t serial, used;
    uint32_t left, top, right, bottom;
};
static struct source_slot sources[CACHE_SLOTS];
static uint64_t cache_clock;
static size_t cached_bytes;

static void discard_source(struct source_slot *slot) {
    if (slot->texture) p_glDeleteTextures(1, &slot->texture);
    cached_bytes -= (size_t)slot->w * slot->h * 4;
    *slot = (struct source_slot){0};
}

static struct source_slot *oldest_source(const struct source_slot *skip) {
    struct source_slot *old = NULL;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        struct source_slot *s = &sources[i];
        if (s != skip && s->texture && (!old || s->used < old->used)) old = s;
    }
    return old;
}

static struct source_slot *get_source(uint64_t serial, uint32_t w, uint32_t h) {
    if (!serial || !w || !h || w > CACHE_LIMIT / 4 / h) return NULL;
    size_t bytes = (size_t)w * h * 4;
    struct source_slot *slot = NULL;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        struct source_slot *s = &sources[i];
        if (s->serial == serial && s->w == w && s->h == h) {
            s->used = ++cache_clock;
            return s;
        }
        if (!s->texture) slot = s;
    }
    if (!slot) slot = oldest_source(NULL);
    cached_bytes -= (size_t)slot->w * slot->h * 4;
    while (cached_bytes + bytes > CACHE_LIMIT) {
        // A single new image always fits. Excess bytes belong to other slots.
        struct source_slot *victim = oldest_source(slot);
        discard_source(victim);
    }
    if (!slot->texture) {
        p_glGenTextures(1, &slot->texture);
        if (!slot->texture) return NULL;
        p_glBindTexture(GL_TEXTURE_2D, slot->texture);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    slot->serial = 0;
    slot->used = ++cache_clock;
    cached_bytes += bytes;
    return slot;
}

static uint8_t *scratch;
static size_t scratch_bytes;

// Keep the fd alive so its inode cannot be reused under a cached image.
// Texture siblings are short-lived and rebound after each acquire fence.
struct dma_slot {
    EGLImageKHR image;
    int fd;
    dev_t dev;
    ino_t ino;
    uint32_t w, h, stride, format;
    uint64_t modifier, used;
    GLuint texture;
    unsigned borrowers;
};
static struct dma_slot images[CACHE_SLOTS];
static size_t dma_bytes;

static void discard_image(struct dma_slot *s) {
    if (!s->image) return;
    if (s->texture) p_glDeleteTextures(1, &s->texture);
    p_eglDestroyImage(dpy, s->image);
    close(s->fd);
    dma_bytes -= (size_t)s->stride * s->h;
    *s = (struct dma_slot){0};
}

void x12_gpu_shutdown(void) {
    if (!ready) {
        return;
    }
    for (int i = 0; i < CACHE_SLOTS; i++) discard_image(&images[i]);
    free(scratch);
    scratch = NULL;
    scratch_bytes = 0;
    x12_gpu_present_shutdown();
    p_glDeleteRenderbuffers(1, &out_rb);
    p_glDeleteFramebuffers(1, &fbo);
    p_glDeleteFramebuffers(1, &copy_fbo);
    p_glDeleteTextures(1, &dst_tex);
    for (int i = 0; i < CACHE_SLOTS; i++) discard_source(&sources[i]);
    p_glDeleteTextures(1, &src_tex);
    p_glDeleteProgram(prog);
    p_glDeleteProgram(fill_prog);
    p_glDeleteProgram(copy_prog);
    p_glDeleteVertexArrays(1, &vao);
    p_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    p_eglTerminate(dpy);
    if (gbm_dev) {
        p_gbm_device_destroy(gbm_dev);
        gbm_dev = 0;
    }
    if (gbm_fd >= 0) {
        close(gbm_fd);
        gbm_fd = -1;
    }
    if (lib_gbm) {
        dlclose(lib_gbm);
        lib_gbm = 0;
    }
    dlclose(lib_egl);
    dlclose(lib_gl);
    lib_egl = lib_gl = 0;
    canvas_w = canvas_h = 0;
    fbo = 0;
    ready = 0;
    canvas_ok = 0;
}

int x12_gpu_ready(void) {
    return ready && canvas_ok;
}

int x12_gpu_canvas(uint32_t w, uint32_t h) {
    if (!ready || !w || !h || w > 8192 || h > 8192) {
        canvas_ok = 0;
        return 0;
    }
    if (canvas_ok && canvas_w == w && canvas_h == h) {
        // a repeat at the live size reports the truth of the canvas,
        // not a success the last attempt may never have earned
        return canvas_ok;
    }
    canvas_ok = 0;
    (void)p_glGetError();
    history_dirty = 0;
    canvas_w = w;
    canvas_h = h;
    src_w_cur = src_h_cur = 0;
    if (!fbo) {
        p_glGenFramebuffers(1, &fbo);
        p_glGenRenderbuffers(1, &out_rb);
        p_glGenTextures(1, &dst_tex);
        p_glGenTextures(1, &src_tex);
        p_glUseProgram(prog);
        p_glUniform1i(u_dst, 1);
        p_glUniform1i(u_src, 0);
        p_glUniform1i(u_dma, 2);
    }
    p_glBindRenderbuffer(GL_RENDERBUFFER, out_rb);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8UI, w, h);
    p_glBindTexture(GL_TEXTURE_2D, dst_tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8UI, w, h, 0, GL_RGBA_INTEGER,
                   GL_UNSIGNED_BYTE, 0);
    p_glBindTexture(GL_TEXTURE_2D, src_tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, out_rb);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
        p_glGetError() != GL_NO_ERROR) {
        fprintf(stderr, "gpu engine: incomplete canvas %ux%u\n", w, h);
        return 0;
    }
    canvas_ok = 1;
    return 1;
}

// folds the rect the pass just painted back into the history texture,
// so the next blend of the same frame stacks over it the way the cpu
// path accumulates fill and views; the sampler lets go during the copy,
// a texture sampled and written in one stream is undefined
static void commit_rect(const struct x12_rect *r) {
    int32_t x0 = r->x < 0 ? 0 : r->x;
    int32_t y0 = r->y < 0 ? 0 : r->y;
    int32_t x1 = r->x + (int32_t)r->w > (int32_t)canvas_w
                     ? (int32_t)canvas_w
                     : r->x + (int32_t)r->w;
    int32_t y1 = r->y + (int32_t)r->h > (int32_t)canvas_h
                     ? (int32_t)canvas_h
                     : r->y + (int32_t)r->h;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    p_glActiveTexture(GL_TEXTURE1);
    p_glBindTexture(GL_TEXTURE_2D, 0);
    p_glBindTexture(GL_TEXTURE_2D, dst_tex);
    p_glCopyTexSubImage2D(GL_TEXTURE_2D, 0, x0, (GLint)(canvas_h - y1), x0,
                          (GLint)(canvas_h - y1), x1 - x0, y1 - y0);
}

int x12_gpu_blend(const struct x12_view *view, const struct x12_bufref *ref,
                  uint32_t scale, const struct x12_rect *rects, int n_rects) {
    return x12_gpu_blend_cached(view, ref, scale, rects, n_rects, 0);
}

#define IMPLICIT_MOD 0x00ffffffffffffffULL

static int egl_ext(const char *name) {
    const char *p = p_eglQueryString(dpy, EGL_EXTENSIONS);
    if (!p) return 0;
    size_t n = strlen(name);
    const char *start = p;
    while ((p = strstr(p, name))) {
        if ((p == start || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return 1;
        p += n;
    }
    return 0;
}

// Both the client and the output BO use one fd, one plane and offset 0.
// Never drop a non-linear modifier to retry an import as linear.
static EGLImageKHR dma_image(int fd, uint32_t w, uint32_t h, uint32_t fmt,
                             uint32_t stride, uint64_t mod) {
    if (!p_eglCreateImageKHR || !p_eglDestroyImage || !p_glEGLImageTargetTexture2DOES ||
        !egl_ext("EGL_EXT_image_dma_buf_import") || !w || !h ||
        stride > INT32_MAX || h > INT32_MAX || stride < (uint64_t)w * 4)
        return EGL_NO_IMAGE_KHR;
    EGLint attrs[17] = {
        EGL_WIDTH, (EGLint)w, EGL_HEIGHT, (EGLint)h,
        EGL_LINUX_DRM_FOURCC_EXT, (EGLint)fmt,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)stride, EGL_NONE
    };
    if (mod != IMPLICIT_MOD && egl_ext("EGL_EXT_image_dma_buf_import_modifiers")) {
        attrs[12] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
        attrs[13] = (EGLint)(uint32_t)mod;
        attrs[14] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
        attrs[15] = (EGLint)(mod >> 32);
        attrs[16] = EGL_NONE;
    } else if (mod && mod != IMPLICIT_MOD) {
        return EGL_NO_IMAGE_KHR;
    }
    return p_eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
}

uint32_t x12_gpu_import(const struct x12_bufref *ref) {
    if (!x12_gpu_ready() || !ref || ref->dmabuf_fd < 0 ||
        (ref->format != X12_FORMAT_XRGB8888 && ref->format != X12_FORMAT_ARGB8888))
        return 0;
    struct stat st;
    struct dma_slot *hit = NULL;
    int cacheable = ref->height && ref->stride && ref->stride <= CACHE_LIMIT / ref->height &&
                    fstat(ref->dmabuf_fd, &st) == 0;
    if (cacheable) {
        for (int i = 0; i < CACHE_SLOTS; i++) {
            struct dma_slot *s = &images[i];
            if (s->image && s->dev == st.st_dev && s->ino == st.st_ino &&
                s->w == ref->width && s->h == ref->height && s->stride == ref->stride &&
                s->format == ref->format && s->modifier == ref->modifier) {
                hit = s;
                hit->used = ++cache_clock;
                break;
            }
        }
    }
    // A Vulkan swapchain commonly cycles through the same DMA-BUFs.
    // Keep the texture sibling alive along with its EGLImage.
    if (hit) {
        hit->borrowers++;
        return hit->texture;
    }
    EGLImageKHR img = dma_image(ref->dmabuf_fd, ref->width,
                          ref->height, ref->format, ref->stride, ref->modifier);
    if (!img) return 0;
    GLuint tex = 0;
    (void)p_glGetError();
    p_glGenTextures(1, &tex);
    p_glActiveTexture(GL_TEXTURE2);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, img);
    if (!tex || p_glGetError() != GL_NO_ERROR) {
        p_eglDestroyImage(dpy, img);
        if (tex) p_glDeleteTextures(1, &tex);
        return 0;
    }
    {
        int fd = cacheable ? fcntl(ref->dmabuf_fd, F_DUPFD_CLOEXEC, 0) : -1;
        if (fd < 0) {
            p_eglDestroyImage(dpy, img);
        } else {
            size_t bytes = (size_t)ref->stride * ref->height;
            struct dma_slot *slot = NULL;
            do {
                struct dma_slot *old = NULL;
                for (int i = 0; i < CACHE_SLOTS; i++) {
                    if (!images[i].image) slot = &images[i];
                    else if (!images[i].borrowers && (!old || images[i].used < old->used)) old = &images[i];
                }
                if (slot && dma_bytes + bytes <= CACHE_LIMIT) break;
                if (!old) {
                    close(fd);
                    p_eglDestroyImage(dpy, img);
                    return tex; // transient texture, every eviction candidate is in use
                }
                discard_image(old);
            } while (1);
            *slot = (struct dma_slot){img, fd, st.st_dev, st.st_ino, ref->width,
                     ref->height, ref->stride, ref->format, ref->modifier, ++cache_clock, tex, 1};
            dma_bytes += bytes;
        }
    }
    static int logged;
    if (!logged) {
        fprintf(stderr, "gpu engine: client EGLImage fourcc=%08x modifier=%016llx\n",
                ref->format, (unsigned long long)ref->modifier);
        logged = 1;
    }
    return tex;
}

void x12_gpu_drop_import(uint32_t texture) {
    if (!texture) return;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (images[i].texture == texture) {
            if (images[i].borrowers) images[i].borrowers--;
            return;
        }
    }
    p_glDeleteTextures(1, &texture);
}

int x12_gpu_blend_cached(const struct x12_view *view, const struct x12_bufref *ref,
                         uint32_t scale, const struct x12_rect *rects, int n_rects,
                         uint64_t serial) {
    return x12_gpu_draw_source(view, ref, scale, rects, n_rects, serial, 0);
}

int x12_gpu_draw_source(const struct x12_view *view, const struct x12_bufref *ref,
                        uint32_t scale, const struct x12_rect *rects, int n_rects,
                        uint64_t serial, uint32_t imported) {
    if (!ready || !canvas_w || !view || (!imported && !ref->pixels) || !n_rects) return 0;
    if (!scale) scale = 256;
    uint32_t src_w = ref->width, src_h = ref->height;
    // A complete opaque replacement never samples the previous image.
    // Materialize the history only if a later blend or scanout needs it.
    int replace = n_rects == 1 && scale == 256 && !view->x && !view->y &&
                  view->w == canvas_w && view->h == canvas_h &&
                  src_w == canvas_w && src_h == canvas_h &&
                  !rects[0].x && !rects[0].y && rects[0].w == canvas_w &&
                  rects[0].h == canvas_h && ref->format == X12_FORMAT_XRGB8888;
    if (history_dirty && !replace) x12_gpu_dst_commit();
    p_glActiveTexture(GL_TEXTURE0);
    struct source_slot *slot = imported ? NULL : get_source(serial, src_w, src_h);
    GLuint texture = slot ? slot->texture : src_tex;
    p_glBindTexture(GL_TEXTURE_2D, texture);
    // Only the recorded subrectangle is valid for this serial. Newly
    // exposed pixels must be uploaded even if the buffer didn't change.
    uint32_t l = 0, t = 0, r = src_w, b = src_h;
    if (slot && scale == 256) {
        l = src_w;
        t = src_h;
        r = b = 0;
        for (int i = 0; i < n_rects; i++) {
            int64_t x = (int64_t)rects[i].x - view->x, y = (int64_t)rects[i].y - view->y;
            int64_t end_x = x + rects[i].w, end_y = y + rects[i].h;
            if (x >= src_w || y >= src_h || end_x <= 0 || end_y <= 0) continue;
            if (x < l) l = x < 0 ? 0 : (uint32_t)x;
            if (y < t) t = y < 0 ? 0 : (uint32_t)y;
            if (end_x > r) r = end_x > src_w ? src_w : (uint32_t)end_x;
            if (end_y > b) b = end_y > src_h ? src_h : (uint32_t)end_y;
        }
        if (r <= l || b <= t) {
            // Complete allocation bookkeeping even for an empty intersection.
            l = t = r = b = 0;
        }
    }
    if (!imported && (!slot || !slot->serial || l < slot->left || t < slot->top ||
                      r > slot->right || b > slot->bottom)) {
        uint32_t *w = slot ? &slot->w : &src_w_cur;
        uint32_t *h = slot ? &slot->h : &src_h_cur;
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (*w != src_w || *h != src_h) {
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8UI, src_w, src_h,
                           0, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, NULL);
            *w = src_w;
            *h = src_h;
        }
        const uint8_t *start = ref->pixels + (size_t)t * ref->stride + l * 4;
        if (ref->stride % 4) {
            for (uint32_t y = t; y < b; y++)
                p_glTexSubImage2D(GL_TEXTURE_2D, 0, l, y, r-l, 1, GL_RGBA_INTEGER,
                                  GL_UNSIGNED_BYTE, start + (size_t)(y-t) * ref->stride);
        } else {
            p_glPixelStorei(GL_UNPACK_ROW_LENGTH, ref->stride / 4);
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, l, t, r-l, b-t,
                              GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, start);
        }
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (slot) {
            if (p_glGetError() != GL_NO_ERROR) {
                discard_source(slot);
                return x12_gpu_blend(view, ref, scale, rects, n_rects);
            }
            slot->serial = serial;
            slot->left = l;
            slot->top = t;
            slot->right = r;
            slot->bottom = b;
        }
    }
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, out_rb);
    p_glViewport(0, 0, (GLsizei)canvas_w, (GLsizei)canvas_h);
    p_glUseProgram(prog);
    p_glUniform1f(u_h, (float)canvas_h);
    p_glActiveTexture(GL_TEXTURE1);
    p_glBindTexture(GL_TEXTURE_2D, dst_tex);
    p_glActiveTexture(GL_TEXTURE2);
    p_glBindTexture(GL_TEXTURE_2D, imported);
    p_glUniform1i(u_imported, imported != 0);
    p_glUniform1i(u_opaque, ref->format == X12_FORMAT_PQ10 ? 2 :
                  ref->format == X12_FORMAT_ARGB8888 ? 0 : 1);
    p_glUniform2i(u_origin, view->x, view->y);
    p_glUniform2i(u_src_size, (int)src_w, (int)src_h);
    p_glUniform4i(u_view, view->x, view->y, (int)view->w, (int)view->h);
    p_glUniform1f(u_scale_f, (float)scale / 256.0f);
    for (int i = 0; i < n_rects; i++) {
        const struct x12_rect *r = &rects[i];
        p_glUniform4f(u_rect, (float)r->x * 2.0f / canvas_w - 1.0f,
                      1.0f - (float)(r->y + r->h) * 2.0f / canvas_h,
                      (float)r->w * 2.0f / canvas_w,
                      (float)r->h * 2.0f / canvas_h);
        p_glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        if (replace) history_dirty = 1;
        else commit_rect(r);
    }
    return 1;
}

void x12_gpu_fill(const struct x12_rect *rects, int n_rects) {
    if (!ready || !canvas_w) {
        return;
    }
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, out_rb);
    p_glViewport(0, 0, (GLsizei)canvas_w, (GLsizei)canvas_h);
    if (history_dirty) x12_gpu_dst_commit();
    p_glUseProgram(fill_prog);
    for (int i = 0; i < n_rects; i++) {
        const struct x12_rect *r = &rects[i];
        p_glUniform4f(u_rect_fill, (float)r->x * 2.0f / canvas_w - 1.0f,
                      1.0f - (float)(r->y + r->h) * 2.0f / canvas_h,
                      (float)r->w * 2.0f / canvas_w,
                      (float)r->h * 2.0f / canvas_h);
        p_glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        commit_rect(r);
    }
}

void x12_gpu_dst_commit(void) {
    history_dirty = 0;
    // the same format both sides, the copy rides the gpu; the sampler
    // of the destination lets go during the copy, a texture sampled and
    // written in one stream is undefined
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, out_rb);
    p_glActiveTexture(GL_TEXTURE1);
    p_glBindTexture(GL_TEXTURE_2D, 0);
    p_glBindTexture(GL_TEXTURE_2D, dst_tex);
    p_glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, (GLsizei)canvas_w,
                          (GLsizei)canvas_h);
}

static int readback_layout_ok(const uint8_t *out, uint32_t stride) {
    uint64_t row = (uint64_t)canvas_w * 4;
    return out && canvas_w && canvas_h && row <= stride &&
        (uint64_t)(canvas_h - 1) * stride + row <= SIZE_MAX;
}

void x12_gpu_readback_rect(uint8_t *out, uint32_t stride, const struct x12_rect *rect) {
    if (!ready || !rect || !readback_layout_ok(out, stride)) return;
    int64_t x1 = (int64_t)rect->x + rect->w, y1 = (int64_t)rect->y + rect->h;
    uint32_t x = rect->x < 0 ? 0 : (uint32_t)rect->x;
    uint32_t y = rect->y < 0 ? 0 : (uint32_t)rect->y;
    if (x1 > canvas_w) x1 = canvas_w;
    if (y1 > canvas_h) y1 = canvas_h;
    if (x1 <= x || y1 <= y) return;
    uint32_t w = x1 - x, h = y1 - y;
    size_t pitch = (size_t)w * 4;
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, out_rb);
    out += (size_t)y * stride + x * 4;
    if (pitch <= SIZE_MAX / h && pitch * h > scratch_bytes) {
        uint8_t *next = realloc(scratch, pitch * h);
        if (next) {
            scratch = next;
            scratch_bytes = pitch * h;
        }
    }
    if (scratch_bytes / h < pitch || h == 1) {
        for (uint32_t i = 0; i < h; i++)
            p_glReadPixels(x, canvas_h - y - 1 - i, w, 1, GL_RGBA_INTEGER,
                           GL_UNSIGNED_BYTE, out + (size_t)i * stride);
        return;
    }
    p_glReadPixels(x, canvas_h - y1, w, h, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, scratch);
    for (uint32_t i = 0; i < h; i++)
        memcpy(out + (size_t)(h - 1 - i) * stride, scratch + i * pitch, pitch);
}

void x12_gpu_readback_band(uint8_t *out, uint32_t stride, uint32_t y0, uint32_t y1) {
    if (y1 > canvas_h || y1 <= y0) return;
    struct x12_rect r = {0, y0, canvas_w, y1 - y0};
    x12_gpu_readback_rect(out, stride, &r);
}

void x12_gpu_readback(uint8_t *out, uint32_t stride) {
    x12_gpu_readback_band(out, stride, 0, canvas_h);
}

// the scanout pass target and state, the attachment rides with the
// caller, the draw only carries the program and its uniforms
static void unorm_draw(int swap, const struct x12_gpu_frame *tile) {
    p_glViewport(0, 0, tile ? tile->width : canvas_w, tile ? tile->height : canvas_h);
    p_glUseProgram(copy_prog);
    // the shared vertex shader needs the full canvas quad
    p_glUniform4f(u_copy_rect, -1.0f, -1.0f, 2.0f, 2.0f);
    p_glUniform2i(u_copy_offset, tile ? tile->origin_x : 0, tile ? tile->origin_y : 0);
    p_glUniform1i(u_copy_swap, swap);
    p_glUniform1i(u_copy_src, 0);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, dst_tex);
    p_glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
}

int x12_gpu_unorm_probe(uint8_t *out, uint32_t stride_bytes) {
    if (!ready || !readback_layout_ok(out, stride_bytes)) {
        return 0;
    }
    if (history_dirty) x12_gpu_dst_commit();
    GLuint rb, fbo_probe;
    p_glGenRenderbuffers(1, &rb);
    p_glBindRenderbuffer(GL_RENDERBUFFER, rb);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, (GLsizei)canvas_w,
                            (GLsizei)canvas_h);
    p_glGenFramebuffers(1, &fbo_probe);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo_probe);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, rb);
    unorm_draw(0,NULL);
    for (uint32_t y = 0; y < canvas_h; y++) {
        p_glReadPixels(0, (GLint)(canvas_h - 1 - y), (GLsizei)canvas_w, 1,
                       GL_RGBA, GL_UNSIGNED_BYTE,
                       out + (size_t)y * stride_bytes);
    }
    p_glDeleteFramebuffers(1, &fbo_probe);
    p_glDeleteRenderbuffers(1, &rb);
    return 1;
}

// Prefer the native layout only if every active KMS plane accepts it.
static int allocate_slot(int b, uint32_t w, uint32_t h, uint32_t fmt,
                         int *export_fd, uint32_t *stride, x12_modifier_check supported) {
    struct x12_pres_bo *pb = &pres[b];
    *export_fd = -1;
    *stride = 0;
    uint32_t flags = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;
    if (!supported) flags |= GBM_BO_USE_LINEAR;
    if (getenv("X12_GBM_DEBUG")) fprintf(stderr, "GBM: slot=%d fourcc=%08x flags=%x mode=%s\n", b, fmt, flags,
            supported ? "driver" : "linear");
    errno = 0;
    pb->bo = p_gbm_bo_create(gbm_dev, w, h, fmt, flags);
    if (!pb->bo) {
        int e = errno;
        fprintf(stderr, "GBM: gbm_bo_create failed fourcc=%08x flags=0x%x errno=%d (%s)\n", fmt, flags, e, e ? strerror(e) : "unset");
        return 0;
    }
    pb->format = p_gbm_bo_get_format(pb->bo);
    pb->stride = p_gbm_bo_get_stride(pb->bo);
    if (getenv("X12_GBM_DEBUG")) fprintf(stderr, "GBM: actual=%08x stride=%u planes=%d offset=%u modifier=%016llx\n",
            pb->format, pb->stride,
            p_gbm_bo_get_plane_count ? p_gbm_bo_get_plane_count(pb->bo) : -1,
            p_gbm_bo_get_offset ? p_gbm_bo_get_offset(pb->bo, 0) : 0,
            (unsigned long long)(p_gbm_bo_get_modifier ? p_gbm_bo_get_modifier(pb->bo) : IMPLICIT_MOD));
    if (pb->format != fmt || pb->stride < (uint64_t)4 * w ||
        (p_gbm_bo_get_plane_count && p_gbm_bo_get_plane_count(pb->bo) != 1) ||
        (p_gbm_bo_get_offset && p_gbm_bo_get_offset(pb->bo, 0) != 0)) {
        return 0;
    }
    uint64_t mod = p_gbm_bo_get_modifier ? p_gbm_bo_get_modifier(pb->bo) : IMPLICIT_MOD;
    if (supported) {
        if (mod == IMPLICIT_MOD || !supported(fmt, mod)) {
            fprintf(stderr, "GBM: rejected layout format=%08x modifier=%016llx\n",
                    fmt, (unsigned long long)mod);
            return 0;
        }
    } else if (mod && mod != IMPLICIT_MOD) return 0;
    pb->modifier = mod;
    int fd = p_gbm_bo_get_fd(pb->bo);
    if (fd < 0) {
        fprintf(stderr, "GBM: gbm_bo_get_fd failed\n");
        return 0;
    }
    EGLint (*egl_error)(void) = dlsym(lib_egl, "eglGetError");
    if (egl_error) (void)egl_error();
    pb->img = dma_image(fd, w, h, fmt, pb->stride, mod);
    if (pb->img == EGL_NO_IMAGE_KHR) {
        fprintf(stderr, "GBM: DMA-BUF import failed EGL=%04x modifiers_ext=%d\n",
                egl_error ? egl_error() : 0, !!egl_ext("EGL_EXT_image_dma_buf_import_modifiers"));
        close(fd);
        return 0;
    }
    (void)p_glGetError();
    p_glGenTextures(1, &pb->tex);
    p_glBindTexture(GL_TEXTURE_2D, pb->tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, pb->img);
    p_glBindFramebuffer(GL_FRAMEBUFFER, copy_fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, pb->tex, 0);
    GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
    GLenum err = p_glGetError();
    if (err || status != GL_FRAMEBUFFER_COMPLETE || getenv("X12_GBM_DEBUG"))
        fprintf(stderr, "GBM: FBO=%04x GL=%04x\n", status, err);
    if (status != GL_FRAMEBUFFER_COMPLETE || err != GL_NO_ERROR) {
        close(fd);
        return 0;
    }
    *export_fd = fd;
    *stride = pb->stride;
    return 1;
}

uint32_t x12_gpu_present_format(int idx) {
    return idx >= 0 && idx < 2 && pres[idx].bo ? pres[idx].format : 0;
}

int x12_gpu_present_setup(uint32_t w, uint32_t h, int fds[2],
                          uint32_t strides[2]) {
    return x12_gpu_setup_checked(w, h, fds, strides, NULL);
}

uint64_t x12_gpu_present_modifier(int idx) {
    return idx >= 0 && idx < 2 && pres[idx].bo ? pres[idx].modifier : IMPLICIT_MOD;
}

int x12_gpu_setup_checked(uint32_t w, uint32_t h, int fds[2],
                          uint32_t strides[2], x12_modifier_check supported) {
    fds[0] = fds[1] = -1;
    strides[0] = strides[1] = 0;
    x12_gpu_present_shutdown();
    if (!x12_gpu_ready() || !gbm_dev || w != canvas_w || h != canvas_h ||
        !p_eglCreateImageKHR || !p_eglDestroyImage || !p_glEGLImageTargetTexture2DOES) {
        return 0;
    }
    const char *ext = p_eglQueryString(dpy, EGL_EXTENSIONS);
    if (!ext || !strstr(ext, "EGL_EXT_image_dma_buf_import")) {
        return 0;
    }
    if (!p_gbm_bo_get_plane_count || !p_gbm_bo_get_offset || !p_gbm_bo_get_modifier)
        supported = NULL;
    const uint32_t formats[] = { GBM_FORMAT_XRGB8888, GBM_FORMAT_ARGB8888,
                                 GBM_FORMAT_ABGR8888 };
    for (size_t i = 0; i < sizeof formats / sizeof formats[0]; ++i) {
        if (allocate_slot(0, w, h, formats[i], &fds[0], &strides[0], supported) &&
            allocate_slot(1, w, h, formats[i], &fds[1], &strides[1], supported)) {
            fprintf(stderr, "gpu engine: allocation=%s output modifier=%016llx\n",
                    supported ? "driver" : "linear",
                    (unsigned long long)pres[0].modifier);
            pres_w = w;
            pres_h = h;
            fprintf(stderr, "gpu engine: GBM pair %ux%u fourcc=0x%08x strides=%u/%u\n",
                    w, h, formats[i], strides[0], strides[1]);
            return 1;
        }
        for (int b = 0; b < 2; ++b) {
            if (fds[b] >= 0) {
                close(fds[b]);
                fds[b] = -1;
            }
            strides[b] = 0;
        }
        x12_gpu_present_shutdown();
    }
    if (supported) {
        fprintf(stderr, "GBM: no compatible driver pair, trying linear\n");
        return x12_gpu_present_setup(w, h, fds, strides);
    }
    fprintf(stderr, "gpu engine: no renderable linear GBM scanout pair\n");
    return 0;
}

static int native_fence(void) {
    if (!egl_ext("EGL_ANDROID_native_fence_sync")) return -1;
    PFNEGLCREATESYNCKHRPROC create = (PFNEGLCREATESYNCKHRPROC)
        p_eglGetProcAddress("eglCreateSyncKHR");
    PFNEGLDESTROYSYNCKHRPROC destroy = (PFNEGLDESTROYSYNCKHRPROC)
        p_eglGetProcAddress("eglDestroySyncKHR");
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC duplicate = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)
        p_eglGetProcAddress("eglDupNativeFenceFDANDROID");
    if (!create || !destroy || !duplicate) return -1;
    EGLSyncKHR sync = create(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    if (!sync) return -1;
    p_glFlush();
    int fd = duplicate(dpy, sync);
    destroy(dpy, sync);
    return fd;
}

void x12_gpu_finish(void) {
    if (ready) p_glFinish();
}

// Keep composition in the original global coordinate space. Crop at
// the last GPU pass so KMS never needs to scan a subregion of a wide BO.
int x12_gpu_setup_heads(const struct x12_rect *rects, x12_modifier_check supported) {
    x12_gpu_present_shutdown();
    if (!rects || !x12_gpu_ready() || !gbm_dev || !p_eglCreateImageKHR ||
        !p_eglDestroyImage || !p_glEGLImageTargetTexture2DOES ||
        !egl_ext("EGL_EXT_image_dma_buf_import")) return 0;
    if (!p_gbm_bo_get_plane_count || !p_gbm_bo_get_offset || !p_gbm_bo_get_modifier)
        supported = NULL;
    int count = 0;
    for (int h=0; h<X12_GPU_HEADS; h++) {
        const struct x12_rect *r=&rects[h];
        if (!r->w && !r->h) continue;
        if (!r->w || !r->h || r->x<0 || r->y<0 ||
            (uint64_t)r->x+r->w > canvas_w || (uint64_t)r->y+r->h > canvas_h) return 0;
        count++;
    }
    if (!count) return 0;
    const uint32_t fmts[]={GBM_FORMAT_XRGB8888,GBM_FORMAT_ARGB8888,GBM_FORMAT_ABGR8888};
    for (int pass=0; pass <= !!supported; pass++) {
        for (size_t f=0; f<sizeof fmts/sizeof fmts[0]; f++) {
            split=1;
            int ok=1;
            for (int h=0; h<X12_GPU_HEADS && ok; h++) {
                const struct x12_rect *r=&rects[h];
                if (!r->w) continue;
                for (int b=0; b<2 && ok; b++) {
                    int k=2*h+b;
                    struct x12_gpu_frame *t=&local[b][h];
                    *t=(struct x12_gpu_frame){.dmabuf_fd=-1,.width=r->w,.height=r->h,
                        .origin_x=r->x,.origin_y=r->y,.format=fmts[f],.slot=b};
                    ok=allocate_slot(k,r->w,r->h,fmts[f],&t->dmabuf_fd,&t->stride,
                                     pass ? NULL : supported);
                    t->modifier=pres[k].modifier;
                }
            }
            if (ok) {
                pres_w=canvas_w;
                pres_h=canvas_h;
                fprintf(stderr,"gpu engine: separate GBM pairs for %d heads, canvas %ux%u\n",
                        count,canvas_w,canvas_h);
                return 1;
            }
            x12_gpu_present_shutdown();
        }
    }
    return 0;
}

int x12_gpu_present_copy(int idx) {
    return x12_gpu_copy_fenced(idx, NULL);
}

int x12_gpu_copy_fenced(int idx, int *fence) {
    if (fence) *fence = -1;
    if (!ready || (unsigned)idx > 1 || !canvas_w ||
        pres_w != canvas_w || pres_h != canvas_h) return 0;
    if (history_dirty) x12_gpu_dst_commit();
    p_glBindFramebuffer(GL_FRAMEBUFFER, copy_fbo);
    for (int h=0; h<(split ? X12_GPU_HEADS : 1); h++) {
        const struct x12_gpu_frame *t=split ? &local[idx][h] : NULL;
        if (t && !t->width) continue;
        struct x12_pres_bo *target=&pres[2*h+idx];
        if (!target->bo) return 0;
        p_glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,
                                 GL_TEXTURE_2D,target->tex,0);
        unorm_draw(1,t);
    }
    // One fence after all draws covers every slice of this frame.
    if (fence) *fence = native_fence();
    if (!fence || *fence < 0) p_glFinish();
    if (p_glGetError() != GL_NO_ERROR) {
        if (fence && *fence >= 0) { close(*fence); *fence = -1; }
        return 0;
    }
    return 1;
}

int x12_gpu_present_readback(int idx, uint8_t *out, uint32_t stride_bytes) {
    if (split) return 0; /* A single slot no longer spans the canvas. */
    if (!ready || idx < 0 || idx > 1 || !pres[idx].bo ||
        !readback_layout_ok(out, stride_bytes)) {
        return 0;
    }
    p_glBindFramebuffer(GL_FRAMEBUFFER, copy_fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, pres[idx].tex, 0);
    for (uint32_t y = 0; y < canvas_h; y++) {
        p_glReadPixels(0, (GLint)y, (GLsizei)canvas_w, 1,
                       GL_RGBA, GL_UNSIGNED_BYTE,
                       out + (size_t)y * stride_bytes);
        uint8_t *row = out + (size_t)y * stride_bytes;
        for (uint32_t x = 0; x < canvas_w; ++x) {
            uint8_t blue = row[4*x+2];
            row[4*x+2] = row[4*x];
            row[4*x] = blue;
        }
    }
    return 1;
}

void x12_gpu_present_shutdown(void) {
    if (split) {
        for (int h=0; h<X12_GPU_HEADS; h++) for (int i=0; i<2; i++) {
            struct x12_gpu_frame *t=&local[i][h];
            if (t->width && t->dmabuf_fd>=0) close(t->dmabuf_fd);
        }
        memset(local,0,sizeof local);
        split=0;
    }
    for (int b = 0; b < 2*X12_GPU_HEADS; b++) {
        if (pres[b].tex) {
            p_glDeleteTextures(1, &pres[b].tex);
            pres[b].tex = 0;
        }
        if (pres[b].img) {
            p_eglDestroyImage(dpy, pres[b].img);
            pres[b].img = 0;
        }
        if (pres[b].bo) {
            p_gbm_bo_destroy(pres[b].bo);
            pres[b].bo = 0;
        }
    }
    pres_w = pres_h = 0;
}
