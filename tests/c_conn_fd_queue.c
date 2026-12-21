// SPDX-License-Identifier: MIT
#include <assert.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "conn.h"

static int frame(struct x12_conn *c, const uint8_t *p, size_t n) {
    (void)c; (void)p; (void)n; return 0;
}
int main(void) {
    static struct x12_conn c, parked, fresh;
    int sockets[2], pipefd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(pipe(pipefd) == 0);
    x12_conn_init(&c, sockets[0]);
    for (int i = 0; i < X12_MAX_FDS; ++i) {
        c.in_fds[i] = dup(pipefd[0]);
        assert(c.in_fds[i] >= 0);
    }
    c.n_in_fds = X12_MAX_FDS;
    char byte = 0;
    struct iovec iov = {&byte, 1};
    union { char bytes[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } control;
    memset(&control, 0, sizeof control);
    struct msghdr msg = {0};
    msg.msg_iov = &iov; msg.msg_iovlen = 1;
    msg.msg_control = control.bytes; msg.msg_controllen = sizeof control.bytes;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pipefd[0], sizeof(int));
    assert(sendmsg(sockets[1], &msg, 0) == 1);
    assert(x12_conn_read(&c, frame) == -1 && c.dead);
    x12_conn_release_fds(&c);
    close(sockets[0]); close(sockets[1]);

    x12_conn_init(&parked, -1);
    parked.resume_token = 123;
    parked.objects.slots[3].kind = OBJ_SURFACE;
    assert(x12_conn_park(&parked, 1000000000));
    x12_conn_init(&fresh, -1);
    fresh.in_fds[0] = dup(pipefd[0]);
    assert(fresh.in_fds[0] >= 0);
    fresh.n_in_fds = 1;
    int transferred = fresh.in_fds[0];
    assert(x12_conn_resume(&fresh, 123) == &parked);
    assert(parked.n_in_fds == 1 && parked.in_fds[0] == transferred && fresh.n_in_fds == 0);
    x12_conn_release_fds(&parked);
    close(pipefd[0]); close(pipefd[1]);
    return 0;
}
