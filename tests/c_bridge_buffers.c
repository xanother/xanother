// SPDX-License-Identifier: MIT
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "../src/bridge/hw-x12/x12-client.c"

static int import_result;
uint32_t x12c_reserve(x12c *c, const char *name, void *user) {
    (void)c; (void)name; (void)user; return 42;
}
int x12c_callfd(x12c *c, const char *iface, const char *request, uint32_t object,
                x12_arg *args, size_t nargs, size_t fd_arg, int fd) {
    (void)c; (void)iface; (void)request; (void)object;
    (void)args; (void)nargs; (void)fd_arg; close(fd); return import_result;
}
int x12c_call(x12c *c, const char *iface, const char *request, uint32_t object,
              x12_arg *args, size_t nargs) {
    (void)c; (void)iface; (void)request; (void)object; (void)args; (void)nargs; return 0;
}
int x12c_buffer_create(x12c *c, uint32_t pool, size_t offset, uint32_t w, uint32_t h,
                       uint32_t format, uint32_t *id, void *user) {
    (void)c; (void)pool; (void)offset; (void)w; (void)h; (void)format; (void)user;
    *id = 43; return 0;
}
int main(void) {
    session = (x12c *)(uintptr_t)1; comp_id = bufman_id = surf_id = pool_id = 1;
    surf_w = 100; surf_h = 80;
    int fds[2]; assert(pipe(fds) == 0);
    import_result = -1;
    assert(x12_bridge_dmabuf_attach(fds[0], 400, 0, 40, 30) == -1);
    assert(surf_w == 100 && surf_h == 80 && fcntl(fds[0], F_GETFD) == -1);
    close(fds[1]);
    assert(pipe(fds) == 0); import_result = 0;
    assert(x12_bridge_dmabuf_attach(fds[0], 400, 0, 40, 30) == 0);
    close(fds[1]);
    assert(surf_w == 40 && surf_h == 30 && dmabuf_ids[0] == 42);
    x12_bridge_dmabuf_reset();
    assert(dmabuf_ids[0] == 0 && buf_retired_n == 1 && buf_retired[0] == 42);
    unsigned char pixels[64]; memset(pixels, 0x7f, sizeof pixels);
    pool_pix = pixels; buf_id = 10;
    assert(do_resize(4, 4));
    for (size_t i = 0; i < sizeof pixels; i++) assert(pixels[i] == 0x7f);
    assert(buf_id == 43 && buf_retired_n == 2 && buf_retired[1] == 10);
    return 0;
}
