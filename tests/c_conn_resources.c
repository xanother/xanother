// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include "conn.h"
static int simulate_success, reads;
int __real_open(const char *, int, ...);
int __wrap_open(const char *path, int flags, ...) {
    (void)path; (void)flags;
    if (simulate_success) return __real_open("/dev/null", O_RDONLY);
    errno = EMFILE; return -1;
}
ssize_t __wrap_read(int fd, void *buffer, size_t count) {
    (void)fd;
    if (++reads == 2) { errno = EINTR; return -1; }
    size_t n = count > 2 ? 2 : count;
    memset(buffer, 0x42, n);
    return (ssize_t)n;
}
int main(void) {
    static struct x12_conn conn;
    conn.resume_token = 42;
    assert(x12_conn_mint_session(&conn) == 0 && conn.resume_token == 0);
    simulate_success = 1;
    assert(x12_conn_mint_session(&conn) == UINT64_C(0x4242424242424242));
    conn.resume_token = 123;
    conn.objects.slots[X12_OBJ_ID_REGISTRY + 1].kind = OBJ_SURFACE;
    conn.netbuf = malloc(4096);
    assert(conn.netbuf);
    conn.netbuf_len = 20;
    assert(x12_conn_park(&conn, 1000000000));
    assert(conn.netbuf == NULL && conn.netbuf_len == 0);
    return 0;
}
