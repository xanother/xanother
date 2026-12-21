// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include "../src/frame/compositor.c"
static int finishes;
int __wrap_fcntl(int fd, int command, ...) {
    (void)fd; (void)command; errno = EMFILE; return -1;
}
void x12_gpu_finish(void) { ++finishes; }
int main(void) {
    struct x12_surface_state surface = {0};
    surface.has_frame = 1;
    surface.fence = -1;
    guard_read(&surface, 7);
    assert(finishes == 1 && surface.fence == -1 && !surface.gpu_read);
    surface.scanned_out = 1;
    guard_read(&surface, 7);
    assert(finishes == 1);
    return 0;
}
