// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <unistd.h>
#include "../src/core/handlers.c"
int main(void) {
    uint32_t size = 0;
    int fd = make_keymap_fd(&size);
    assert(fd >= 0 && size > 0);
    int seals = fcntl(fd, F_GET_SEALS);
    assert(seals >= 0 && (seals & (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL)) ==
                         (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL));
    char byte;
    assert(read(fd, &byte, 1) == 1);
    errno = 0; assert(ftruncate(fd, 0) < 0 && errno == EPERM);
    errno = 0; assert(write(fd, "x", 1) < 0 && errno == EPERM);
    close(fd);
    return 0;
}
